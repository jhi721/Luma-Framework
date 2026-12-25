// The game's last scene pass (UE3's uber post process: depth of field, bloom, vignette, tonemap, color grading LUT), of the 36
// "Tonemap*.ps_5_0.hlsl". Each is one permutation of the game's and declares its constants and textures, whose registers all differ:
// DOF_MODE                0: tunnel vision over the half resolution buffer, 1: reference DOF, 2: bokeh layers
// TONEMAPPER              0: none (gamma 2.2), 1: filmic, 2: split (linear below ImageAdjustments2.z, filmic above). Only 2 was seen in game.
// IMAGE_GRAIN             0/1
// SEPARATE_TRANSLUCENCY   0/1
//
// HDR keeps the native grade as the complete color reference (its per channel hue, saturation, tint and whitening) and replaces its
// relative luminance only: the tonemapper's linear part, continued without its shoulder, through a reversibly bounded read of the same
// LUT. A max-channel rolloff to the peak maps that to the display. SDR has none of it.
#ifndef BORDERLANDS_2_TONEMAP_HLSL
#define BORDERLANDS_2_TONEMAP_HLSL

// clang-format off
#include "Includes/Common.hlsl"
#include "Includes/Core/Samplers.hlsl"
#include "Includes/Tonemap/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, EncodeGammaCanvas
#include "Includes/Tonemap/Reinhard.hlsl"
// clang-format on

Texture2D<float4> bl2_bloom : register(t120, LUMA_TEXTURE_SPACE); // Core's pyramid, with an alpha of 1. Empty while "Luma Bloom" is off.

// Of the game's bloom in Luma's, which is wider: measured on the game's own frames
static const float BLOOM_ENERGY = 0.158;

static const float MAX_SCENE_COLOR = 4.0; // The game stores its bloom and blurred scene divided by it

#if DOF_MODE != 0
#include "Includes/SceneDepth.hlsl"

// 0: in focus, 1: out of focus
float GetUnfocusedAmount(float depth)
{
   const float relativeDepth = depth - PackedParameters.x;
   const float amount = pow(saturate(abs(relativeDepth) * PackedParameters.y), PackedParameters.z);
   return max(PackedParameters.w, min(amount, relativeDepth < 0.0 ? MinMaxBlurClamp.x : MinMaxBlurClamp.y));
}

// The scene with its depth
float4 SampleSceneAndDepth(float2 uv)
{
   const float4 scene = SceneColor.SampleLevel(SceneColorSampler, uv, 0.0);
   return float4(scene.rgb, DecodeSceneDepth(scene.a));
}
#endif

#if DOF_MODE == 1
float3 ReferenceDepthOfField(float2 uv)
{
   const float4 center = SampleSceneAndDepth(uv);
   const int radius = clamp(int(DOFKernelSize.x), 1, 14);
   const float bias = 0.37;
   const float radiusScale = radius + 1.0 - bias * 2.0;
   const float centerCircle = GetUnfocusedAmount(center.a) * radiusScale + bias;
   float4 sum = float4(0.0, 0.0, 0.0, 0.00001);
   [loop] for (int y = -radius; y <= radius; y++)
   {
      [loop] for (int x = -radius; x <= radius; x++)
      {
         const float4 tap = SampleSceneAndDepth(uv + MinMaxBlurClamp.zw * float2(x, y));
         float circle = GetUnfocusedAmount(tap.a) * radiusScale + bias;
         // What is behind the center doesn't leak into it
         if (centerCircle < circle && tap.a > center.a)
         {
            circle = centerCircle;
         }
         sum += float4(tap.rgb, 1.0) * (saturate(circle - length(float2(x, y) + 0.25)) / (circle * circle));
      }
   }
   return sum.rgb / sum.a;
}
#else
float4 SampleHalfResolution(float2 uv)
{
   return HalfResolutionScene.Sample(HalfResolutionSceneSampler, clamp(uv, HalfResMaskRect.xy, HalfResMaskRect.zw));
}
#endif

#if DOF_MODE == 0
float3 TunnelVisionDepthOfField(float2 quarterUV, float2 uv, float2 halfUV)
{
   const float2 tunnel = (float2(quarterUV.x, quarterUV.y + DOFKernelSize.w) * 2.0 - 1.0) * DOFKernelSize.z;
   const float sharp = 1.0 - saturate(dot(tunnel, tunnel));
   const float4 blurred = SampleHalfResolution(halfUV);
   const float3 scene = SceneColor.SampleLevel(SceneColorSampler, uv, 0.0).rgb;
   return lerp(blurred.rgb * MAX_SCENE_COLOR, scene, saturate(blurred.a + sharp));
}
#endif

#if DOF_MODE == 2
float3 BokehDepthOfField(float2 uv, float2 halfUV)
{
   const float4 scene = SampleSceneAndDepth(uv);
   const float4 blurred = SampleHalfResolution(halfUV);
   const float3 focused = lerp(blurred.rgb, scene.rgb, blurred.a);
   const float2 layerUV = clamp(halfUV, HalfResMaskRect.xy, HalfResMaskRect.zw) * float2(0.5, 1.0);
   const float4 background = BokehLayers.Sample(BokehLayersSampler, layerUV + float2(0.5, 0.0));
   const float4 foreground = BokehLayers.Sample(BokehLayersSampler, layerUV);
   const float inFocus = 1.0 - saturate(GetUnfocusedAmount(scene.a) * 5.0);
   // Color, and how much of the full resolution shows through
   float4 merged = float4(lerp(focused, background.rgb / max(background.a, 0.001), saturate(background.a * DOFKernelSize.y)), 0.0);
   merged = lerp(merged, float4(focused, 1.0), inFocus);
   merged = lerp(merged, float4(foreground.rgb / max(foreground.a, 0.001), 0.0), saturate(foreground.a * DOFKernelSize.y));
   return lerp(merged.rgb, focused, merged.a);
}
#endif

float3 ApplyVignette(float3 color, float2 uv)
{
   if (VignetteSettings.x <= 0.01)
   {
      return color;
   }
   const float weight = saturate(VignetteTexture.Sample(VignetteTextureSampler, uv * 2.0).x + VignetteSettings.y);
   const float3 tinted = lerp(color * VignetteColor.rgb, color, uv.y);
   return lerp(color, lerp(color * tinted, color, weight), LumaSettings.GameSettings.VignetteIntensity);
}

// The game's curve, per channel, to gamma space
float3 ApplyNativeCurve(float3 color)
{
#if TONEMAPPER == 0
   return saturate(pow(abs(color), 1.0 / 2.2));
#else
   const float3 filmic = color / abs(color + ImageAdjustments2.x) * ImageAdjustments2.y;
#if TONEMAPPER == 1
   return saturate(filmic);
#else
   const float3 low = pow(abs(color * ImageAdjustments2.w), 1.0 / 2.2);
   const float3 split = lerp(low, filmic, saturate((color - ImageAdjustments2.z) * 10000.0));
   return saturate(lerp(split, filmic, ImageAdjustments3.x));
#endif
#endif
}

// "noise": 0 to 1
float3 ApplyGrain(float3 colorGamma, float noise)
{
#if IMAGE_GRAIN
   const float3 dark = 1.0 - colorGamma;
   return saturate(colorGamma + (noise - 0.5) * (dark * dark * ImageAdjustments1.w + 1.0 / 256.0));
#else
   return colorGamma;
#endif
}

// 16 slices of 16x16 side by side, blue picks the slice. The slice comes from blue * 14.9999 and its weight from blue * 15, as in the game.
float3 SampleColorGrade(float3 colorGamma)
{
   const float slice = floor(colorGamma.b * 14.9999);
   const float2 uv = float2(slice / 16.0 + colorGamma.r * (15.0 / 256.0), colorGamma.g * (15.0 / 16.0)) + float2(0.5 / 256.0, 0.5 / 16.0);
   const float3 low = ColorGradingLUT.Sample(ColorGradingLUTSampler, uv).rgb;
   const float3 high = ColorGradingLUT.Sample(ColorGradingLUTSampler, uv + float2(1.0 / 16.0, 0.0)).rgb;
   return lerp(low, high, colorGamma.b * 15.0 - slice);
}

// Ordered comparisons, outside of which NaN is too
bool IsFinitePositive(float3 value)
{
   return all(value >= 0.0) && all(value <= FLT_MAX);
}

// The relative luminance (BT.709, 1 = paper white) of the graded scene without the curve's shoulder and clip. Below the shoulder the curve is
// (color * gain)^(1/2.2): continued, it's the scene times the gain. False where the curve has no such part, or for a color that isn't one.
bool TryGetExtendedLuminance(float3 color, float noise, out float luminance)
{
   luminance = 0.0;
#if TONEMAPPER == 1
   return false;
#else
#if TONEMAPPER == 2
   const float gain = ImageAdjustments2.w;
   if (!(gain > 0.0 && gain <= FLT_MAX) || ImageAdjustments3.x != 0.0)
   {
      return false;
   }
   const float3 extended = color * gain;
#else
   const float3 extended = color;
#endif
   if (!IsFinitePositive(color) || !IsFinitePositive(extended))
   {
      return false;
   }
   // One scale for the three channels brings the color into the LUT's range, and is undone after it. The LUT is read and written in gamma
   // space, the scale is in linear light on both sides.
   const float shoulder = 0.75;
   const float maxChannel = max3(extended);
   const float scale = maxChannel > shoulder ? Reinhard::ReinhardAdvanced(maxChannel.xxx, shoulder).x / maxChannel : 1.0;
   if (!(scale > 0.0 && scale <= 1.0))
   {
      return false;
   }
   const float3 bounded = ApplyGrain(saturate(linear_to_gamma(extended * scale, GCT_NONE)), noise);
   // The slice weight goes a hair past 1, which can take a channel below 0
   const float3 graded = max(0.0, gamma_to_linear(SampleColorGrade(bounded), GCT_MIRROR)) / scale;
   luminance = GetLuminance(graded, CS_BT709);
   return IsFinitePositive(graded);
#endif
}

// The native color's RGB ratios at another relative luminance. A color without ratios (black, or not finite) stays.
float3 SetNativeLuminance(float3 nativeColor, float luminance)
{
   const float nativeLuminance = GetLuminance(nativeColor, CS_BT709);
   if (!IsFinitePositive(nativeColor) || !(nativeLuminance >= 1e-6 && nativeLuminance <= FLT_MAX))
   {
      return luminance == 0.0 ? 0.0 : nativeColor;
   }
   const float3 color = nativeColor * (luminance / nativeLuminance);
   return IsFinitePositive(color) ? color : nativeColor;
}

struct Input
{
   float4 quarterUV : TEXCOORD0; // zw: of the bloom
#if DOF_MODE == 1
   float2 uv : TEXCOORD1;
#else
   float4 uv : TEXCOORD1; // zw: of the half resolution buffer
#endif
#if IMAGE_GRAIN
   float2 pixel : TEXCOORD2;
#endif
};

float4 main(Input input) : SV_Target0
{
   const float2 uv = input.uv.xy;
#if DOF_MODE == 0
   float3 color = TunnelVisionDepthOfField(input.quarterUV.zw, uv, input.uv.zw);
#elif DOF_MODE == 1
   float3 color = ReferenceDepthOfField(uv);
#else
   float3 color = BokehDepthOfField(uv, input.uv.zw);
#endif

#if SEPARATE_TRANSLUCENCY
   const float4 translucency = SeparateTranslucency.Sample(SeparateTranslucencySampler, uv);
   color = color * translucency.a + translucency.rgb;
#endif

   const float4 lumaBloom = bl2_bloom.SampleLevel(LumaLinearClampSampler, input.quarterUV.zw, 0.0);
   if (lumaBloom.a > 0.0)
   {
      color += lumaBloom.rgb * BloomTintAndScreenBlendThreshold.rgb * (MAX_SCENE_COLOR * BLOOM_ENERGY * LumaSettings.GameSettings.BloomIntensity);
   }
   else
   {
      // The bloom fades where the scene is already bright, by the game's weights
      const float bloomWeight = saturate(exp2(dot(color, float3(0.3, 0.59, 0.11)) * -3.0) * BloomTintAndScreenBlendThreshold.w);
      color += Bloom.Sample(BloomSampler, input.quarterUV.zw).rgb * BloomTintAndScreenBlendThreshold.rgb * (MAX_SCENE_COLOR * bloomWeight);
   }

   color = ApplyVignette(color * LumaSettings.GameSettings.Exposure, uv);

#if IMAGE_GRAIN
   const float noise = NoiseTexture.Sample(NoiseTextureSampler, (input.pixel + ImageAdjustments1.xy) / 64.0).x;
#else
   const float noise = 0.5;
#endif
   float3 gradedColor = gamma_to_linear(SampleColorGrade(ApplyGrain(ApplyNativeCurve(color), noise)), GCT_MIRROR);

   [branch] if (TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1)
   {
      float luminance;
      if (TryGetExtendedLuminance(color, noise, luminance))
      {
         gradedColor = SetNativeLuminance(gradedColor, luminance);
      }
      // The native grade already turned the hue of the highlights, as its reference would
      gradedColor = GammaCanvasDisplayMap(gradedColor, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, /*hueEmulation*/ 0.0);
   }
   return float4(EncodeGammaCanvas(gradedColor, uv, LumaSettings.GameSettings.Dithering > 0.5), 0.0);
}

#endif // BORDERLANDS_2_TONEMAP_HLSL
