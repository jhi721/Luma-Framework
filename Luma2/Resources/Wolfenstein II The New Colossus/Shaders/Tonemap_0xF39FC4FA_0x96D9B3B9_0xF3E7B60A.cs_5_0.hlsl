// Wolfenstein II, "computepostprocess", the tonemap: distortions, chromatic aberration, bloom, exposure, the full screen effects, vignette, the
// grade by luminance range, and a per channel Hable curve that was clipped at 1. Its math is the game's, with HDR added after the grade.
// The hashes are the same shader of the game's sets: NVIDIA, AMD, and NVIDIA with shading rate images.
#include "Includes/Common.hlsl"
#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl"

cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 ManualExposureParms : packoffset(c0); // z: under water, w: how far the change to or from it is
   float4 ResolutionScale : packoffset(c1); // The scale, 1 / the scale
   float4 Time : packoffset(c2);
   float4 NearDeath : packoffset(c3); // Intensity, two heart beats
   float4 Suffocation : packoffset(c4); // x: suffocation, z: sprint
   float4 Simulation : packoffset(c5);
   float4 ChromaticAberrationVignette : packoffset(c6); // Aberration's scale and power, vignette's
   float4 PositionToViewTexture : packoffset(c7); // zw: 1 / size
   float4 ColorCorrection : packoffset(c8); // z: lens flares, w: contrast around 0.5 on the encoded color
   float4 TonemapParms : packoffset(c9); // Scene, bloom, aspect ratio, lens dirt
   float4 VignetteColor : packoffset(c10);
   float4 ColorCorrectionRange : packoffset(c11); // Shadows to midtones scale and bias, midtones to highlights
   // The shadows' value, what the midtones add to it, what the highlights add
   float4 ColorCorrectionSaturation : packoffset(c12);
   float4 ColorCorrectionGamma : packoffset(c13);
   float4 ColorCorrectionHighlightScale : packoffset(c14);
   float4 ColorCorrectionMidtoneScale : packoffset(c15);
   float4 ColorCorrectionShadowScale : packoffset(c16);
   float4 ColorCorrectionCurve0 : packoffset(c17);
   float4 ColorCorrectionCurve1 : packoffset(c18);
}

cbuffer _instanceUniforms_ubo : register(b0, space1)
{
   float4 InstancePositionToViewTexture; // zw: 1 / size
}

GAME_TEXTURE(ExposureMap, 0, 1)
GAME_TEXTURE(WaterNormalsMap, 0, 2)
GAME_TEXTURE(PostDistortionMap, 0, 3)
GAME_TEXTURE(EffectsMask, 0, 4)
GAME_TEXTURE(BloomMap, 0, 5)
GAME_TEXTURE(FlaresMap, 0, 6)
GAME_TEXTURE(BloomDustMap, 0, 7)
GAME_TEXTURE(PhosphorDots, 0, 8)
GAME_TEXTURE(VHSNoise, 0, 9)
GAME_TEXTURE(SprintMask, 1, 1)
GAME_TEXTURE(SceneMap, 1, 2) // Linear
[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u3, space1); // R11G11B10_FLOAT, or R16G16B16A16_FLOAT upgraded

// ====================== The game's effects, before the grade ======================

float3 SampleScene(float2 uv)
{
   return SAMPLE(SceneMap, ClampToScaled(uv, ResolutionScale.xy, PositionToViewTexture.zw)).rgb;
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
      const float2 screenUV = undistortedUV * ResolutionScale.zw;
      const float3 mask = SAMPLE(EffectsMask, float2(screenUV.x, 1.0 - screenUV.y)).xyz;
      uv += centered * (-0.125 * nearDeath * mask.y * ResolutionScale.xy) * (NearDeath.y * nearDeath);
      masks.xy = mask.xz;
   }
   const float sprint = saturate(Suffocation.z);
   if (sprint > 0.0)
   {
      const float2 direction = centered / max(length(centered), 1e-6);
      const float angle = FastAcos(direction.x) / (2.0 * PI);
      const float2 polar = float2(dot(direction, centered), direction.y < 0.0 ? 1.0 - angle : angle);
      const float2 scroll = float2(Time.x * -0.3, 0.0);
      const float streaks = SAMPLE(SprintMask, polar * float2(0.3, 1.0) + scroll).x * SAMPLE(SprintMask, polar * float2(0.05, 5.0) + scroll).y;
      masks.z = streaks * streaks;
      const float vignette = GetSprintVignette(centered, sprint);
      uv -= direction * (saturate(masks.z * vignette) * vignette * 0.2);
   }
   const float simulation = saturate(Simulation.x);
   if (simulation > 0.0)
   {
      float wave = sqr(saturate(sin(undistortedUV.y * 15.0 + Time.x * 3.3) + cos(undistortedUV.y * 13.0 + undistortedUV.x + Time.x * 1.3) * 0.5));
      wave *= 0.05 * 0.75 * simulation * sqr(saturate(abs(centered.y - 0.125) - 0.5));
      wave += 0.1 * (abs(sin(undistortedUV.y + undistortedUV.x + Time.x * 9.1)) * 0.2 + 3.0) * sqr(saturate(abs(centered.y) - 0.75) * 8.0);
      uv.x += wave;
   }
   return uv;
}

float3 ApplyEffectColors(float3 color, float2 undistortedUV, float2 centered, float3 masks)
{
   const float nearDeath = saturate(NearDeath.x);
   if (nearDeath > 0.0)
   {
      const float beat = NearDeath.z * nearDeath;
      const float2 scaledCentered = (undistortedUV * ResolutionScale.xy * 2.0 - 1.0) * 0.8; // The game's: not the inverse scale here
      const float vignette = dot(scaledCentered, scaledCentered) * 0.9;
      color = lerp(color, dot(color, 0.333), saturate((vignette + 0.125) * nearDeath));
      const float edge = max(0.0, vignette - 0.0125);
      const float3 overbright = color * beat * 0.25;
      color = color * saturate(1.0 - masks.y * nearDeath) + overbright * overbright * overbright * saturate(edge * edge * edge);
      color = lerp(color, color * float3(1.0, 0.1, 0.0) + color * color, saturate(beat * masks.x * 1.25));
   }
   const float suffocation = saturate(Suffocation.x);
   if (suffocation > 0.0)
   {
      float gray = dot(color, float3(0.8, 0.15, 0.05)) * saturate(1.0 - dot(centered, centered) * 0.9);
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
      const float2 screenUV = undistortedUV * ResolutionScale.zw;
      const float vignette = dot(centered, centered) * 0.9;
      float3 crt = lerp(1.0, SAMPLE(PhosphorDots, screenUV * float2(32.0, 16.0) * 3.5).rgb, saturate(vignette + 0.125));
      const float scanlines = abs(frac((undistortedUV.y + vignette * centered.y * 0.05) * 64.0 - Time.x) - 0.5);
      crt *= lerp(1.0, lerp(float3(0.05, 0.2, 0.1), float3(1.2, 1.1, 0.9), scanlines) + 0.25, vignette);
      color *= lerp(1.0, crt, saturate(vignette) * simulation);
      // The game reads it twice at one place
      const float3 noise = SAMPLE(VHSNoise, Time.x * float2(11.0, -0.14) + screenUV * float2(2.0, 0.4) + sin(Time.x) * 0.1).xyz;
      color = lerp(color, saturate(0.5 + noise.yxy + noise.yzz), saturate(noise.y * noise.x * vignette * vignette * sqr(abs(centered.y)) * 0.5));
   }
   return color;
}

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

// From the curve to the canvas' code values, before any clip
float3 EncodeGrade(float3 toneMapped, float gamma)
{
   const float3 code = linear_to_sRGB_gamma(pow(max(0.0, toneMapped * ToneCurveScale), gamma), GCT_NONE);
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

// The game's 4x4 Bayer matrix, 0 to 15
float GetBayer(uint2 pixel)
{
   static const uint2 BAYER = uint2(2068378560u, 1500172770u);
   const uint2 cell = pixel & 3u;
   return float((BAYER[cell.x >> 1u] >> ((cell.y + (cell.x & 1u) * 4u) * 4u)) & 15u);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const float exposure = SAMPLE(ExposureMap, 0.5).x * LumaSettings.GameSettings.Exposure;
   const float2 undistortedUV = ApplyWaterTransition((float2(id.xy) + 0.5) * InstancePositionToViewTexture.zw);
   const float2 unscaledUV = undistortedUV / ResolutionScale.xy;
   const float2 centered = (undistortedUV * ResolutionScale.zw * 2.0 - 1.0) * 0.8;
   float3 masks;
   const float2 uv = ApplyEffectDistortions(undistortedUV + (SAMPLE(PostDistortionMap, unscaledUV).xy - 127.0 / 255.0) * 0.1, undistortedUV, centered, masks);

   float2 aberration = unscaledUV - 0.5;
   const float radius = max(length(aberration), 1e-6); // The game divides by 0 at the exact center
   aberration *= (ChromaticAberrationVignette.x + ManualExposureParms.w * 0.005) * pow(radius, ChromaticAberrationVignette.y * lerp(1.0, 0.2, ManualExposureParms.w)) / radius * ResolutionScale.xy;
   float3 color = float3(0.5, 0.0, 0.0) * SampleScene(uv - aberration);
   color += float3(0.3, 0.25, 0.0) * SampleScene(uv - aberration * 0.5);
   color += float3(0.2, 0.5, 0.2) * SampleScene(uv);
   color += float3(0.0, 0.25, 0.3) * SampleScene(uv + aberration * 0.5);
   color += float3(0.0, 0.0, 0.5) * SampleScene(uv + aberration);

   const float3 bloom = SAMPLE(BloomMap, unscaledUV).rgb * LumaSettings.GameSettings.BloomIntensity;
   const float3 flares = SAMPLE(FlaresMap, uv).rgb * ColorCorrection.z;
   const float vignette = 1.0 - pow(radius, ChromaticAberrationVignette.w) / radius * ChromaticAberrationVignette.z * LumaSettings.GameSettings.VignetteIntensity;
   const float3 lensDirt = SAMPLE(BloomDustMap, uv / ResolutionScale.xy * 1.4 * float2(1.0, TonemapParms.z)).rgb;
   color += flares + (flares + bloom * lensDirt) * TonemapParms.w;
   color = (color * TonemapParms.x + bloom * TonemapParms.y) * exposure;
   color = ApplyEffectColors(color, undistortedUV, centered, masks);
   color = lerp(color, VignetteColor.rgb, 1.0 - vignette);

   // --- The grade ---
   const float luminance = dot(color, BT709Weights);
   const float midtones = saturate(luminance * ColorCorrectionRange.x + ColorCorrectionRange.y);
   const float highlights = saturate(luminance * ColorCorrectionRange.z + ColorCorrectionRange.w);
   const float grading = LumaSettings.GameSettings.ColorGradingIntensity;
   const float saturation = lerp(1.0, ColorCorrectionSaturation.z * highlights + ColorCorrectionSaturation.y * midtones + ColorCorrectionSaturation.x, grading);
   const float gamma = lerp(1.0, ColorCorrectionGamma.z * highlights + ColorCorrectionGamma.y * midtones + ColorCorrectionGamma.x, grading);
   const float4 scale = lerp(float4(1.0, 1.0, 1.0, 0.0), ColorCorrectionHighlightScale * highlights + ColorCorrectionMidtoneScale * midtones + ColorCorrectionShadowScale, grading);
   color = max(0.0, lerp(luminance, color, saturation) * scale.rgb + scale.a);
   color = min(color, 1e6); // An infinite channel would make the curve NaN

   float3 canvas;
   [branch] if (TONEMAP_TYPE >= 1)
   {
      // Both keep the game's color from before its clip. SDR turns the clip into a rolloff, HDR gives the highlights their light back.
      canvas = DisplayMap(EncodeGrade(ToneCurve(color), gamma), color, gamma);
   }
   else
   {
      const float dither = (GetBayer(id.xy) / 8.0 - 1.0) / 255.0;
      canvas = saturate(lerp(0.5, saturate(linear_to_sRGB_gamma(pow(max(0.0, ToneCurve(color) * ToneCurveScale), gamma), GCT_NONE) + dither), ColorCorrection.w));
   }
   Target[id.xy] = float4(canvas, 1.0);
}
