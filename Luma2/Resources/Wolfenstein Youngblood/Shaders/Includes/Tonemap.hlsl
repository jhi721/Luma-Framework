// Wolfenstein Youngblood, "computepostprocess", the tonemap: distortions, dark vision, chromatic aberration, bloom, exposure, the full screen
// effects, gradient, vignette, the grade by luminance range, and a per channel Hable curve that was clipped at 1. Its math is the game's, with
// HDR added after the grade. TONEMAP_CCTV: for the views of the game's cameras.
#include "Includes/Common.hlsl"
#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl"

cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 ManualExposureParms : packoffset(c0); // z: under water, w: how far the change to or from it is
   float4 ResolutionScale : packoffset(c1); // The scale, 1 / the scale
   float4 Time : packoffset(c2);
   float4 RenderViewSize : packoffset(c3); // Drawn size / the target's, and the inverse, which takes a uv of the target to one of the image
   float4 ForcedAspectScale : packoffset(c4);
   float4 NearDeath : packoffset(c5); // Intensity, two heart beats
   float4 Suffocation : packoffset(c6); // x: suffocation, z: sprint
   float4 Simulation : packoffset(c7);
   float4 DarkVision : packoffset(c8);
   float4 ChromaticAberrationVignette : packoffset(c9); // Aberration's scale and power, vignette's strength and aspect
   float4 PositionToViewTexture : packoffset(c10); // zw: 1 / size
   float4 ColorCorrection : packoffset(c11); // z: lens flares, w: contrast around 0.5 on the encoded color
   float4 VignetteParms : packoffset(c12); // From a square to a circle, size, inner and outer power
   float4 GradientParms : packoffset(c13); // Angle, 1 / length, offset, opacity
   float4 GradientParms2 : packoffset(c14); // x: a texel of its map
   float4 TonemapParms : packoffset(c15); // Scene, bloom, aspect ratio, lens dirt
   float4 GradientColor : packoffset(c16); // sRGB code values
   float4 VignetteColor : packoffset(c17);
   float4 ColorCorrectionRange : packoffset(c18); // Shadows to midtones scale and bias, midtones to highlights
   // The shadows' value, what the midtones add to it, what the highlights add
   float4 ColorCorrectionSaturation : packoffset(c19);
   float4 ColorCorrectionGamma : packoffset(c20);
   float4 ColorCorrectionHighlightScale : packoffset(c21);
   float4 ColorCorrectionMidtoneScale : packoffset(c22);
   float4 ColorCorrectionShadowScale : packoffset(c23);
   float4 ColorCorrectionMasterSaturation : packoffset(c24); // x: above 1, the saturation is applied to the encoded color
   float4 ColorCorrectionCurve0 : packoffset(c25);
   float4 ColorCorrectionCurve1 : packoffset(c26);
}

cbuffer _instanceUniforms_ubo : register(b0, space1)
{
   float4 InstancePositionToViewTexture : packoffset(c0); // zw: 1 / size
   float4 TargetSize : packoffset(c1); // zw: 1 / size
#if TONEMAP_CCTV
   float4 RandomInt : packoffset(c2);
#endif
}

GAME_TEXTURE(ExposureMap, 0, 1)
GAME_TEXTURE(WaterNormalsMap, 0, 2)
GAME_TEXTURE(PostDistortionMap, 0, 3)
GAME_TEXTURE(EffectsMask, 0, 4)
GAME_TEXTURE(BloomMap, 0, 5)
GAME_TEXTURE(FlaresMap, 0, 6)
GAME_TEXTURE(GradientMap, 0, 7)
GAME_TEXTURE(BloomDustMap, 0, 8)
GAME_TEXTURE(DarkVisionRamp, 0, 9)
GAME_TEXTURE(PhosphorDots, 0, 10)
GAME_TEXTURE(VHSNoise, 0, 11)
GAME_TEXTURE(SprintMask, 1, 1)
GAME_TEXTURE(NoiseMap, 1, 2)
GAME_TEXTURE(SceneMap, 1, 3) // Linear
[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u4, space1); // R11G11B10_FLOAT, or R16G16B16A16_FLOAT upgraded

// ====================== The game's effects, before the grade ======================

// Not negative, as the game's R11G11B10_FLOAT: in 16 bit what is blended after the TAA, or in a view without one, can leave that
float3 SampleScene(float2 uv)
{
   return max(0.0, SAMPLE(SceneMap, ClampToScaled(uv, ResolutionScale.xy, PositionToViewTexture.zw)).rgb);
}

// The game's 4x4 Bayer matrix, 0 to 15
float GetBayer(uint2 pixel)
{
   static const uint2 BAYER = uint2(2068378560u, 1500172770u);
   const uint2 cell = pixel & 3u;
   return float((BAYER[cell.x >> 1u] >> ((cell.y + (cell.x & 1u) * 4u) * 4u)) & 15u);
}

// Half a step of 8 bits up or down
float GetDither(uint2 pixel)
{
   return (GetBayer(pixel) / 8.0 - 1.0) / 255.0;
}

float2 ApplyWaterTransition(float2 uv)
{
   const float transition = ManualExposureParms.w;
   if (transition <= 1e-5)
   {
      return uv;
   }
   const bool underWater = ManualExposureParms.z > 0.0;
   uv = ((uv * ResolutionScale.zw - 0.5) * lerp(1.0, 0.8, transition) + 0.5) * ResolutionScale.xy;
   const float2 tiling = underWater ? float2(0.05, 0.05) : float2(0.2, 0.05);
   const float2 translation = underWater ? 0.0 : float2(0.0, Time.x * 0.1);
   const float2 refraction = (SAMPLE(WaterNormalsMap, (uv * tiling - translation) * ResolutionScale.zw).xy * 2.0 - 1.0) * 0.25;
   const float weight = saturate(lerp(0.015, 0.2 * refraction.x + 0.1, saturate(1.0 - abs(transition * 2.0 - 1.0))));
   return uv - weight * refraction * saturate(transition) * ResolutionScale.xy;
}

// Squared twice, from the center
float GetSprintVignette(float2 centered, float sprint)
{
   const float vignette = saturate(dot(centered, centered) - 0.1);
   return vignette * vignette * sprint;
}

// "masks": the near death's two, then the sprint's
float2 ApplyEffectDistortions(float2 uv, float2 undistortedUV, float2 centered, out float3 masks)
{
   masks = 0.0;
   const float nearDeath = saturate(NearDeath.x);
   if (nearDeath > 0.0)
   {
      const float3 mask = SAMPLE(EffectsMask, float2(undistortedUV.x, 1.0 - undistortedUV.y)).xyz;
      uv += centered * (-0.125 * nearDeath * mask.y * ResolutionScale.xy) * (NearDeath.y * nearDeath);
      masks.xy = mask.xz;
   }
   const float sprint = saturate(Suffocation.z);
   if (sprint > 0.0)
   {
      float2 direction = centered * ResolutionScale.xy;
      direction /= max(length(direction), 1e-6);
      const float angle = FastAcos(direction.x) / (2.0 * PI);
      const float2 polar = float2(dot(direction, centered), direction.y < 0.0 ? 1.0 - angle : angle);
      const float2 scroll = float2(Time.x * -0.3, 0.0);
      const float streaks = SAMPLE(SprintMask, polar * float2(0.3, 1.0) + scroll).x * SAMPLE(SprintMask, polar * float2(0.05, 5.0) + scroll).y;
      masks.z = streaks * streaks;
      const float vignette = GetSprintVignette(centered, sprint);
      uv -= direction * (saturate(masks.z * vignette) * vignette * 0.2) * ResolutionScale.xy;
   }
   const float simulation = saturate(Simulation.x);
   if (simulation > 0.0)
   {
      float wave = sqr(saturate(sin(undistortedUV.y * 15.0 + Time.x * 3.3) + cos(undistortedUV.y * 13.0 + undistortedUV.x + Time.x * 1.3) * 0.5));
      wave *= 0.05 * 0.75 * simulation * sqr(saturate(abs(centered.y - 0.125) - 0.5));
      wave += 0.1 * (abs(sin(undistortedUV.y + undistortedUV.x + Time.x * 9.1)) * 0.2 + 3.0) * sqr(saturate(abs(centered.y) - 0.75) * 8.0) * ResolutionScale.x;
      uv.x += wave;
   }
   return uv;
}

// 1 in the center, 0 at the edges. "position": -1 to 1.
float GetSquareVignette(float2 position)
{
   const float2 uv = saturate(position * 0.5 + 0.5);
   const float2 sides = uv * (1.0 - uv.yx);
   return sides.x * sides.y * 16.0;
}

// The dark vision's cells, 7 from the center to the end of the longer side
static const float CellsPerHalf = 7.0;

float3 GetCellNoise(float2 cell)
{
   return SAMPLE(NoiseMap, abs(cell) * (1.0 / (CellsPerHalf * 2.0))).xyz;
}

// The point that moves around in a cell, 0 to 1
float2 GetCellPoint(float2 cell)
{
   const float3 random = GetCellNoise(cell);
   const float2 speed = (random.x * random.z * float2(0.25, 0.75) + float2(0.95, 0.75)) * Time.x * float2(1.37, 1.18);
   return sin(speed + 2.0 * PI * random.xy) * 0.45 + 0.5;
}

// A Voronoi pattern that refracts each cell its own way. "edges": what the scene is multiplied by. "vignette": how far it goes to black.
float2 ApplyDarkVisionCells(float2 uv, float2 undistortedUV, out float edges, out float vignette)
{
   edges = 1.0;
   vignette = 0.0;
   const float vision = DarkVision.x;
   [branch] if (vision <= 0.0)
   {
      return uv;
   }
   const float2 position = undistortedUV * 2.0 - 1.0;
   const float2 cells = position * (TargetSize.xy * (1.0 / max(TargetSize.x, TargetSize.y))) * CellsPerHalf;
   const float2 cell = floor(cells);
   const float2 inCell = frac(cells);
   float nearest = 4096.0; // Squared
   float2 nearestNeighbor = 0.0;
   float2 toNearest = 0.0;
   for (int y = -1; y <= 1; y++)
   {
      for (int x = -1; x <= 1; x++)
      {
         const float2 neighbor = float2(x, y);
         const float2 toPoint = neighbor + GetCellPoint(cell + neighbor) - inCell;
         const float squared = dot(toPoint, toPoint);
         if (squared < nearest)
         {
            nearest = squared;
            nearestNeighbor = neighbor;
            toNearest = toPoint;
         }
      }
   }
   float edgeDistance = 4096.0;
   for (int j = -2; j <= 2; j++)
   {
      for (int i = -2; i <= 2; i++)
      {
         const float2 neighbor = nearestNeighbor + float2(i, j);
         const float2 toPoint = neighbor + GetCellPoint(cell + neighbor) - inCell;
         const float2 between = toPoint - toNearest;
         if (dot(between, between) > 0.00001) // Not the nearest itself
         {
            edgeDistance = min(edgeDistance, dot(0.5 * (toNearest + toPoint), normalize(between)));
         }
      }
   }
   const float intensity = sqr(min(length(position), 1.0)) * vision;
   edges = lerp(1.0, 0.8, edgeDistance < 0.02 ? intensity : 0.0);
   vignette = (1.0 - saturate(GetSquareVignette(position))) * vision;
   return uv + (GetCellNoise(cell + nearestNeighbor).xy - 0.5) * (0.1 * intensity) * ResolutionScale.xy;
}

// How far the scene goes to "VignetteColor"
float GetVignette(float2 lensUV)
{
   if (ChromaticAberrationVignette.z <= 0.0)
   {
      return 0.0;
   }
   const float2 position = (lensUV * 2.0 - 1.0) * float2(ChromaticAberrationVignette.w, 1.0) * VignetteParms.y;
   float light = lerp(GetSquareVignette(position), 1.0 - length(position), VignetteParms.x);
   light = 1.0 - saturate(pow(max(0.0, 1.0 - light), VignetteParms.z));
   light = saturate(pow(light, VignetteParms.w));
   return (1.0 - light) * ChromaticAberrationVignette.z;
}

// How much of the scene is left over "GradientColor"
float GetGradient(float2 lensUV, uint2 pixel)
{
   if (GradientParms.w <= 0.0)
   {
      return 1.0;
   }
   const float2 position = float2(lensUV.x, 1.0 - lensUV.y) * 2.0 - 1.0;
   float2 direction;
   sincos(GradientParms.x, direction.y, direction.x);
   const float along = clamp(dot(position + direction * GradientParms.z, direction) * GradientParms.y, -1.0, 1.0) * 0.5 + 0.5;
   const float halfTexel = GradientParms2.x * 0.5;
   const float curve = SAMPLE(GradientMap, float2(min(max(halfTexel, along + GetDither(pixel)), 1.0 - halfTexel), 0.5)).r;
   return lerp(1.0, gamma_sRGB_to_linear1(curve, GCT_NONE), linear_to_sRGB_gamma1(GradientParms.w, GCT_NONE));
}

float3 ApplyEffectColors(float3 color, float2 undistortedUV, float2 centered, float3 masks)
{
   const float radial = dot(centered, centered) * 0.9;
   [branch] if (DarkVision.x > 0.0)
   {
      // At full strength the ramp is all that's left, so nothing is above 1
      const float code = linear_to_sRGB_gamma1(dot(color, BT709Weights), GCT_NONE);
      const float3 ramp = SAMPLE(DarkVisionRamp, float2(saturate(code), 0.5)).rgb;
      color = lerp(color, gamma_sRGB_to_linear(ramp, GCT_NONE), DarkVision.x);
   }
   const float nearDeath = saturate(NearDeath.x);
   if (nearDeath > 0.0)
   {
      const float beat = NearDeath.z * nearDeath;
      color = lerp(color, dot(color, 0.333), saturate((radial + 0.125) * nearDeath));
      const float edge = max(0.0, radial - 0.0125);
      const float3 overbright = color * beat * 0.25;
      color = color * saturate(1.0 - masks.y * nearDeath) + overbright * overbright * overbright * saturate(edge * edge * edge);
      color = lerp(color, color * float3(1.0, 0.1, 0.0) + color * color, saturate(beat * masks.x * 1.25));
   }
   const float suffocation = saturate(Suffocation.x);
   if (suffocation > 0.0)
   {
      float gray = dot(color, float3(0.8, 0.15, 0.05)) * saturate(1.0 - radial);
      gray = lerp(gray * gray, gray, 0.5);
      const float blend = min(1.0 + (0.875 - suffocation) * 8.0, suffocation * (8.0 / 7.0));
      color = lerp(color, gray, blend * blend);
   }
   const float sprint = saturate(Suffocation.z);
   if (sprint > 0.0)
   {
      color += color * 3.0 * (masks.z * saturate((GetSprintVignette(centered, sprint) - masks.z) * 10.0));
   }
   const float simulation = saturate(Simulation.x);
   if (simulation > 0.0)
   {
      float3 crt = lerp(1.0, SAMPLE(PhosphorDots, undistortedUV * float2(32.0, 16.0) * 3.5).rgb, saturate(radial + 0.125));
      const float scanlines = abs(frac((undistortedUV.y + radial * centered.y * 0.05) * 64.0 - Time.x) - 0.5);
      crt *= lerp(1.0, lerp(float3(0.05, 0.2, 0.1), float3(1.2, 1.1, 0.9), scanlines) + 0.25, radial);
      color *= lerp(1.0, crt, saturate(radial) * simulation);
      // The game reads it twice at one place
      const float3 noise = SAMPLE(VHSNoise, Time.x * float2(11.0, -0.14) + undistortedUV * float2(2.0, 0.4) + sin(Time.x) * 0.1).xyz;
      color = lerp(color, saturate(0.5 + noise.yxy + noise.yzz), saturate(noise.y * noise.x * radial * radial * sqr(abs(centered.y)) * 0.5));
   }
   return color;
}

#if TONEMAP_CCTV

// Around the center of 0 to 1. The game also bends uvs of its scaled image, which aren't centered below 100%.
float2 ApplyBarrel(float2 uv)
{
   uv = uv * 2.0 - 1.0;
   uv.x *= 1.0 + sqr(abs(uv.y) * 0.2);
   uv.y *= 1.0 + sqr(abs(uv.x) * 0.2);
   return uv * 0.5 + 0.5;
}

// Lines that slide sideways, and a glitch every 10 seconds
float2 ApplyCameraDistortion(float2 uv, float2 lensUV)
{
   const float frequency = saturate(sin(Time.x * 60.0 + lensUV.y * 10.0) + 0.1 * sin(Time.x * 300.0));
   const float center = 0.98 - step(0.95, frac(Time.x * 0.1)) * sin(Time.x * 15.0);
   float shift = 2.0 * smoothstep(0.01, 0.0, abs(sin(3.14 * lensUV.y - Time.x)));
   shift += 2.0 * smoothstep(0.01, 0.0, abs(sin(4.71 * lensUV.y - Time.x + 0.5)));
   shift += smoothstep(0.08, 0.0, abs(lensUV.y - center)) * (frequency * 2.0 - 20.0);
   shift += 25.0 * smoothstep(1.0, 0.96, lensUV.y) * smoothstep(0.0, 0.01, lensUV.y - 0.96);
   uv.x += shift * TargetSize.z * ResolutionScale.x;
   return ApplyBarrel(uv);
}

// After the grade, before the curve. The order of the terms in the sines is the game's: they are noise, and rounding shows in them.
float3 ApplyCameraColors(float3 color, float2 undistortedUV, float2 lensUV)
{
   const float2 size = TargetSize.xy * ResolutionScale.xy;
   const float interlacing = sin(undistortedUV.y * size.y + Time.x * 2.0);
   const float oddLines = interlacing > 0.0 ? 1.0 : 0.0;
   color *= 0.9 + 0.2 * interlacing;
   color *= (int(undistortedUV.x * size.x) & 3) >= 2 ? 0.35 : 1.0;
   color *= 5.0;
   const float fade = lerp(0.7, 1.0, 1.0 - abs(2.0 * lensUV.x - 1.0));
   color *= max(1.0, 1.2 * fade * smoothstep(0.0, 0.01, abs(sin(2.0 * Time.x - lensUV.y)) - 0.7));
   color *= max(1.0, 1.25 * step(0.999, frac(sin(Time.x * 0.01 + size.y * undistortedUV.y))) * oddLines);
   color *= 0.98 + 0.035 * sin(25.0 * Time.x);
   const float2 grainUV = undistortedUV + float2(int2(RandomInt.xy) & 1023) / 1023.0;
   const float grain = frac(sin(grainUV.x + grainUV.y * 521.0 + Time.x) * 493013.0);
   color *= max(0.65, oddLines * grain * float3(0.95, 1.0, 0.98));
   return color * (smoothstep(0.0, 0.05, min(lensUV.x, lensUV.y)) * smoothstep(1.0, 0.95, max(lensUV.x, lensUV.y)));
}

#endif // TONEMAP_CCTV

// ====================== The tone curve ======================

// Hable's, per channel: (A c^2 + P c + R) / (A c^2 + B c + D) - W. "ToneCurveScale" brings it to its white before the grade's gamma.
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

// From the curve to encoded color, before any clip
float3 EncodeToneMapped(float3 toneMapped, float gamma)
{
   return linear_to_sRGB_gamma(pow(max(0.0, toneMapped * ToneCurveScale), gamma), GCT_NONE);
}

// The game's, for a master saturation above 1: a scale of HSV's saturation, which leaves the largest channel as it is. The game clipped the
// color before it.
float3 ApplyEncodedSaturation(float3 code, float saturation)
{
   return ColorCorrectionMasterSaturation.x > 1.0 ? lerp(max3(code), code, saturation) : code;
}

float3 ApplyEncodedContrast(float3 code)
{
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
// the most, and for all three, to keep the hue and the whitening the shoulder gives.
float GetHighlightGain(float3 c, float gamma)
{
   const float peak = max3(c);
   const float2 curves = float2(ToneCurveWithoutShoulder(peak.xxx).x, ToneCurve(peak.xxx).x);
   const float2 light = gamma_to_linear(max(0.0, ApplyEncodedContrast(EncodeToneMapped(curves.xyy, gamma))), GCT_NONE).xy;
   return max(1.0, light.x / max(light.y, FLT_MIN));
}

// ====================== Luma's canvas ======================

// "code": the grade before its clip. "c": the scene before the curve.
float3 DisplayMap(float3 code, float3 c, float gamma, float saturation)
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
            const float3 colorful = ApplyEncodedContrast(ApplyEncodedSaturation(EncodeToneMapped(ToneCurveWithoutShoulder(c), gamma), saturation));
            color = lerp(gamma_to_linear(max(0.0, colorful), GCT_NONE), color, blowout);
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

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const float exposure = SAMPLE(ExposureMap, 0.5).x * LumaSettings.GameSettings.Exposure;
   float2 uv = ApplyWaterTransition((float2(id.xy) + 0.5) * InstancePositionToViewTexture.zw);
   const float2 undistortedUV = uv * RenderViewSize.zw; // Of the image, the others are of the target
   const float2 centered = (undistortedUV * 2.0 - 1.0) * 0.8;
   uv += (SAMPLE(PostDistortionMap, undistortedUV * ForcedAspectScale.xy).xy - 127.0 / 255.0) * 0.1;
   float3 masks;
   uv = ApplyEffectDistortions(uv, undistortedUV, centered, masks);
   float2 lensUV = undistortedUV;
#if TONEMAP_CCTV
   lensUV = ApplyBarrel(lensUV);
   uv = ApplyCameraDistortion(uv, lensUV);
#endif
   float cellEdges;
   float darkVisionVignette;
   uv = ApplyDarkVisionCells(uv, undistortedUV, cellEdges, darkVisionVignette);

   float2 aberration = lensUV - 0.5;
   const float radius = max(length(aberration), 1e-6); // The game divides by 0 at the exact center
   aberration *= (ChromaticAberrationVignette.x + ManualExposureParms.w * 0.005) * pow(radius, ChromaticAberrationVignette.y * lerp(1.0, 0.2, ManualExposureParms.w)) / radius * ResolutionScale.xy;
   float3 color = float3(0.5, 0.0, 0.0) * SampleScene(uv - aberration);
   color += float3(0.3, 0.25, 0.0) * SampleScene(uv - aberration * 0.5);
   color += float3(0.2, 0.5, 0.2) * SampleScene(uv);
   color += float3(0.0, 0.25, 0.3) * SampleScene(uv + aberration * 0.5);
   color += float3(0.0, 0.0, 0.5) * SampleScene(uv + aberration);
   color *= cellEdges;

   const float3 bloom = SAMPLE(BloomMap, uv * ResolutionScale.zw).rgb * LumaSettings.GameSettings.BloomIntensity;
   const float3 flares = SAMPLE(FlaresMap, uv).rgb * ColorCorrection.z;
   const float3 lensDirt = SAMPLE(BloomDustMap, uv / ResolutionScale.xy * 1.4 * float2(1.0, TonemapParms.z)).rgb;
   color += flares + (flares + bloom * lensDirt) * TonemapParms.w;
   color = (color * TonemapParms.x + bloom * TonemapParms.y) * exposure;
   color = ApplyEffectColors(color, undistortedUV, centered, masks);
   color = lerp(gamma_sRGB_to_linear(GradientColor.rgb, GCT_NONE), color, GetGradient(lensUV, id.xy));
   color = lerp(color, VignetteColor.rgb, GetVignette(lensUV) * LumaSettings.GameSettings.VignetteIntensity);
   color *= 1.0 - darkVisionVignette;

   // --- The grade ---
   const float luminance = dot(color, BT709Weights);
   const float midtones = saturate(luminance * ColorCorrectionRange.x + ColorCorrectionRange.y);
   const float highlights = saturate(luminance * ColorCorrectionRange.z + ColorCorrectionRange.w);
   const float grading = LumaSettings.GameSettings.ColorGradingIntensity;
   const float saturation = lerp(1.0, ColorCorrectionSaturation.z * highlights + ColorCorrectionSaturation.y * midtones + ColorCorrectionSaturation.x, grading);
   const float gamma = lerp(1.0, ColorCorrectionGamma.z * highlights + ColorCorrectionGamma.y * midtones + ColorCorrectionGamma.x, grading);
   const float4 scale = lerp(float4(1.0, 1.0, 1.0, 0.0), ColorCorrectionHighlightScale * highlights + ColorCorrectionMidtoneScale * midtones + ColorCorrectionShadowScale, grading);
   if (ColorCorrectionMasterSaturation.x <= 1.0) // Else "ApplyEncodedSaturation"
   {
      color = lerp(luminance, color, saturation);
   }
   color = color * scale.rgb + scale.a;
#if TONEMAP_CCTV
   color = ApplyCameraColors(color, undistortedUV, lensUV);
#endif
   color = min(max(0.0, color), 1e6); // An infinite channel would make the curve NaN

   float3 code = EncodeToneMapped(ToneCurve(color), gamma);
   float3 canvas;
   [branch] if (TONEMAP_TYPE >= 1)
   {
      // Both keep the game's color from before its clip. SDR turns the clip into a rolloff, HDR gives the highlights their light back.
      code = ApplyEncodedContrast(ApplyEncodedSaturation(code, saturation));
      canvas = DisplayMap(code, color, gamma, saturation);
   }
   else
   {
      code = saturate(code + GetDither(id.xy));
      canvas = saturate(ApplyEncodedContrast(ApplyEncodedSaturation(code, saturation)));
   }
   Target[id.xy] = float4(canvas, 1.0);
}
