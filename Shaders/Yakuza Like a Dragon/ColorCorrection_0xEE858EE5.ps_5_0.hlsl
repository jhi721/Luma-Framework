// Yakuza: Like a Dragon - ps_color_correction: the linear BT.709 scene (R11G11B10F) through the tonemap curve, exposure, three blended 32^3
// LUTs, a Y'CbCr contrast grade and an HSL lightness power, gamma 2.2 encoded. The glow, the UI and the present follow.
// HDR: the curve continues along its tangent, and a max-channel scale carries what is above white through the [0,1] grade.
// clang-format off
// "Common.hlsl" first: it defines the game's settings struct
#include "Includes/Common.hlsl"
#include "Includes/Canvas.hlsl"
#include "../Includes/GammaCanvasDisplayMap.hlsl"
// clang-format on

// fxc flags the early return of "MacLeodBoynton::SolvePurity()" as an uninitialized result (X4000), at code generation
#pragma warning(disable : 4000)

cbuffer cb1 : register(b1)
{
   float4 cb1[54]; // Lottes' tonemapper. c52: contrast, saturation, crosstalk, crosstalk saturation. c53: contrast, b, c, shoulder
}
cbuffer cb9 : register(b9)
{
   float4 cb9[3]; // c0 xyz: exposure, c1 xyz: Y'CbCr grade, c1 w: flags (2 = LUTs, 1 = Y'CbCr grade), c2: LUT weights, encoding power, HSL lightness
}
cbuffer cb12 : register(b12)
{
   float4 cb12[30]; // c29 zw: inverse resolution
}

Texture2D<float4> SceneTexture : register(t0);
Texture3D<float4> LUT0Texture : register(t2);
Texture3D<float4> LUT1Texture : register(t3);
Texture3D<float4> LUT2Texture : register(t4);
Texture2D<float4> MaskTexture : register(t5);
StructuredBuffer<uint> ModeBuffer : register(t19);
SamplerState SceneSampler : register(s0);
SamplerState LUT0Sampler : register(s2);
SamplerState LUT1Sampler : register(s3);
SamplerState LUT2Sampler : register(s4);
SamplerState MaskSampler : register(s5);

static const float3x3 BT709_To_XYZ_Game = {0.412456393, 0.357576102, 0.180437505, 0.212672904, 0.715152204, 0.0721750036, 0.0193339009, 0.119191997, 0.950304091};

// x^a / (x^(a w) y + z)
float3 VanillaCurve(float3 x)
{
   const float3 logPower = log2(max(x, 1e-7)) * cb1[53].x;
   return exp2(logPower) / (exp2(logPower * cb1[53].w) * cb1[53].y + cb1[53].z);
}

// The curve continued along its tangent above its inflection point, or above mid gray where the inflection is lower: the toe stays
// vanilla, the shoulder's compression is removed
float3 ExtendedCurve(float3 x, float3 vanilla, out float pivotOutput)
{
   const float a = cb1[53].x;
   const float w = cb1[53].w;
   float pivot = MidGray;
   // With s = x^(a w) y / (x^(a w) y + z), the second derivative's root is 2 a w^2 s^2 - (w (2 a - 1) + a w^2) s + (a - 1) = 0
   if (a > 1.0)
   {
      const float b = w * (2.0 * a - 1.0) + a * w * w;
      const float s = 2.0 * (a - 1.0) / (b + sqrt(max(b * b - 8.0 * a * w * w * (a - 1.0), 0.0)));
      pivot = max(pivot, pow(max(s * cb1[53].z / (max(1.0 - s, 1e-4) * cb1[53].y), 1e-7), 1.0 / (a * w)));
   }
   const float pivotTerm = pow(pivot, a * w) * cb1[53].y;
   pivotOutput = VanillaCurve(pivot).x;
   const float pivotSlope = pivotOutput / pivot * a * (1.0 - w * pivotTerm / (pivotTerm + cb1[53].z));
   return select(x > pivot, pivotOutput + pivotSlope * (x - pivot), vanilla);
}

// The HSV saturation coordinate, 0 for black
float HSVSaturation(float3 rgb)
{
   const float rgbMax = max3(rgb);
   return (rgbMax - min3(rgb)) / (rgbMax + (abs(rgbMax) < 1e-6 ? 1.0 : 0.0));
}

// Mode flag 4096 ("enable_maintaining_sat", set in every scene's data): the curve's output keeps its hue and HSV value, its HSV saturation is
// rebuilt from the scene's and fades to white as "crosstalk" (the BT.601 weighted sum of the linear curve output, in [0,1]) nears 1
float3 ApplyHSVSaturation(float3 scene, float3 curved, float crosstalk)
{
   const float3 normalizedScene = scene / max(max3(scene), 0.0001);
   const float sceneMax = max3(normalizedScene);
   float saturation = pow(HSVSaturation(normalizedScene), cb1[52].w / max(1e-7, cb1[52].y + 1.0));
   saturation = pow(saturation - pow(crosstalk, cb1[52].z * cb1[52].z) * saturation, 1.0 / cb1[52].w);
   saturation = max(saturation, HSVSaturation(scene / (1.0 + scene)));

   // The fully saturated color of the curve's hue
   const float curvedMax = max3(curved);
   const float curvedMin = min3(curved);
   const float3 hueColor = curvedMax > curvedMin ? (curved - curvedMin) / (curvedMax - curvedMin) : float3(1.0, 0.0, 0.0);
   return (1.0 + (hueColor - 1.0) * saturation) * sceneMax * curvedMax;
}

// The scene's tonemap by the mode flags. The scenes' data only uses the last branch, with 4096: the others have no shoulder to extend.
float3 TonemapScene(float3 scene, uint mode, bool extend)
{
   if (mode & 8u)
   {
      return scene;
   }
   if (mode & 4u)
   {
      // log10(Y + 1) * 2.504 with the scene's chromaticity
      const float y = dot(scene, BT709_To_XYZ_Game[1]);
      return y > 0.0 ? scene * (0.753810287 * log2(1.0 + y) / y) : 0.0;
   }
   if (mode & 256u)
   {
      // S-Log3 of the scene in its camera primaries
      float3 color = mul(float3x3(1.84681118, -0.525995314, -0.210548878, -0.444158286, 1.25945723, 0.149401665, 0.0408610515, 0.0156430397, 0.868326843), mul(BT709_To_XYZ_Game, scene));
      return select(color < 0.0112500004, color * 6774.24854 + 95.0, log2(5.26315784 * (max(color, 0.0) + 0.00999999978)) * 78.7193451 + 420.0) * 0.000977517106;
   }
   const float3 vanilla = VanillaCurve(scene);
   float pivotOutput = 1.0;
   const float3 extended = extend ? ExtendedCurve(scene, vanilla, pivotOutput) : vanilla;
   if (mode & 4096u)
   {
      // HDR: the crosstalk whitens toward the display's peak, not toward SDR white (neon kept the SDR whitening otherwise). Its input stays
      // vanilla up to the curve's pivot, where the extended curve is vanilla too, and [pivot, peak] maps onto [pivot, 1] above it
      const float weightedCurve = dot(extended, float3(0.298999995, 0.587000012, 0.114)); // BT.601 weights on the curve's linear output
      const float white = extend ? max(PeakWhiteNits / max(GamePaperWhiteNits, 1.0), 1.0) : 1.0;
      const float pivotCurve = min(pivotOutput, 1.0);
      const float crosstalkInput = weightedCurve <= pivotCurve ? weightedCurve : pivotCurve + (weightedCurve - pivotCurve) * (1.0 - pivotCurve) / max(white - pivotCurve, 1e-4);
      const float3 saturated = ApplyHSVSaturation(scene, vanilla, saturate(crosstalkInput));
      return extend ? saturated * (max3(extended) / max(max3(saturated), 1e-7)) : saturated;
   }
   [branch] if (extend && any(extended != vanilla))
   {
      // The vanilla shoulder turns bright colors (fire toward yellow), its tangent doesn't: take the vanilla hue
      return max(0.0, BT2020_To_BT709(MacLeodBoynton::HueOnlyBT2020(BT709_To_BT2020(extended), BT709_To_BT2020(vanilla))));
   }
   return extended;
}

// Encoded in, encoded out, for [0,1]
float3 ApplyColorGrading(float3 color)
{
   const uint flags = asuint(cb9[1].w);
   if (flags & 2u)
   {
      const float3 uvw = lerp(color, 0.5, 1.0 / 32.0);
      const float3 graded = lerp(LUT0Texture.Sample(LUT0Sampler, uvw).rgb, LUT1Texture.Sample(LUT1Sampler, uvw).rgb, cb9[2].x);
      color = lerp(graded, LUT2Texture.Sample(LUT2Sampler, uvw).rgb, cb9[2].y);
   }
   if (flags & 1u)
   {
      // A cubic with its ends fixed on each channel and on luma (c1.z: how much on luma), xy: its slopes at 0 and 1
      const float3 c = saturate(color);
      const float luma = dot(color, float3(0.298999995, 0.587000012, 0.114));
      const float cb = dot(color, float3(-0.168740004, -0.331259996, 0.5));
      const float cr = dot(color, float3(0.5, -0.418689996, -0.0813099965));
      const float y = saturate(luma);
      const float2 slopes = -cb9[1].xy;
      const float newLuma = luma + 3.0 * cb9[1].z * (slopes.x * y * sqr(1.0 - y) + slopes.y * y * y * (y - 1.0));
      const float3 channels = 3.0 * (1.0 - cb9[1].z) * (slopes.x * c * sqr(1.0 - c) + slopes.y * c * c * (c - 1.0));
      color = channels + newLuma + float3(1.40199995 * cr, -0.344139993 * cb - 0.714139998 * cr, 1.77199996 * cb);
   }
   return color;
}

void main(linear noperspective float4 v0 : SV_POSITION0, out float4 o0 : SV_Target0)
{
   const float2 uv = cb12[29].zw * v0.xy;
   const float4 scene = SceneTexture.Sample(SceneSampler, uv);
   const bool hdr = IsHdr();

   float3 color = max(0.0, TonemapScene(scene.rgb * LumaSettings.GameSettings.Exposure, ModeBuffer[1], hdr));
   color = pow(cb9[0].xyz * color, cb9[2].z);

   // The grade only takes [0,1]: one scale on the max channel brings the color there (none below 0.75 linear), and comes off after it
   float scale = 1.0; // Linear
#if TONEMAP_TYPE >= 1
   const float maxChannel = pow(max3(color), DefaultGamma);
   if (maxChannel > 0.75)
   {
      scale = Reinhard::ReinhardPiecewise(maxChannel, 1.0, 0.75) / maxChannel;
      color *= pow(scale, 1.0 / DefaultGamma);
   }
#endif
   color = saturate(color);
   color = saturate(lerp(color, ApplyColorGrading(color), LumaSettings.GameSettings.ColorGradingIntensity));
   color = linear_to_gamma(max(0.0, ApplyHSLLightnessPower(gamma_to_linear(color), 1.0 / (cb9[2].w + 0.5))) / scale);

   // Where the mask is 0 the scene target holds an image that is encoded already
   const float mask = MaskTexture.Sample(MaskSampler, uv).w;
#if TONEMAP_TYPE >= 1
   color = lerp(saturate(scene.rgb), color, mask);
#else
   color = saturate(lerp(scene.rgb, color, mask));
#endif

   float3 displayLinear = CanvasToDisplay(gamma_to_linear(color));
#if TONEMAP_TYPE >= 1
   [branch] if (hdr)
   {
      // The hue is the vanilla curve's already, the display map adds none of its own (its last argument)
      displayLinear = GammaCanvasDisplayMap(displayLinear, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, 0.0);
   }
   else
   {
      displayLinear = GammaCanvasDisplayMapSDR(displayLinear);
   }
#endif
   o0 = float4(EncodeCanvas(displayLinear), scene.w);
}
