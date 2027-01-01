// DOOM Eternal, "computepostprocess": distortions, blurs, chromatic aberration, rain, bloom, lens flares, exposure, the grading LUT, vignettes,
// highlighted enemies, the full screen overlays, the retro render modes, and a per channel Hable curve that the final pass clipped at 1. Its math
// is the game's, with HDR added at the curve. The game's own HDR (bit 0 of its flags) is left out: Luma replaces it.
// The hashes are NVIDIA's and AMD's.
#include "Includes/Common.hlsl"

cbuffer viewUniforms : register(b0, space0)
{
   float4 ProjectionMatrixZ;
   float4 ProjectionMatrixY;
   float4 RenderViewSize;
   float4 ScaleableGaussianBlurParms;
   float4 FrameNumber;
   float4 VignetteColor;
   float4 PingParms; // Origin, distance it has reached
   float4 ScreenOverlay0TintColor;
   float4 ScreenOverlay0Parms0;
   float4 ScreenOverlay0Parms1;
   float4 ScreenOverlay1TintColor;
   float4 ScreenOverlay1Parms0;
   float4 ScreenOverlay1Parms1;
   float4 ScreenOverlay2TintColor;
   float4 ScreenOverlay2Parms0;
   float4 ScreenOverlay2Parms1;
   float4 EMInterference;
   float4 RandomInt; // Integers
   float4 ColorCorrectionFilter; // Tint, saturation
   float4 ColorCorrectionCurve0;
   float4 ColorCorrectionCurve1;
   float CustomViewProjectionDepthRangeNDC;
   float CustomViewProjectionDepthBias;
   float FrustumVecTL_X;
   float FrustumVecTL_Y;
   float FrustumVecTL_Z;
   float FrustumVecDirX_X;
   float FrustumVecDirX_Y;
   float FrustumVecDirX_Z;
   float FrustumVecDirY_X;
   float FrustumVecDirY_Y;
   float FrustumVecDirY_Z;
   float GlobalViewOrigin_X;
   float GlobalViewOrigin_Y;
   float GlobalViewOrigin_Z;
   float GlobalViewOriginDeltaToPrev_X;
   float GlobalViewOriginDeltaToPrev_Y;
   float GlobalViewOriginDeltaToPrev_Z;
   float LightGridBounds;
   uint LightGridCascades;
   float LightGridResolution_X;
   float LightGridResolution_Y;
   float LightGridResolution_Z;
   float HDRDisplayMinStops;
   float HDRDisplayMidPoint;
   float HDRDisplayMaxStops;
   float ViewAspectRatio;
   uint RenderMode; // 1 to 7: retro looks. 3 has 16 levels, 5 is a VHS tape, 6 and 7 have large pixels.
   float Time;
   float DoubleVision;
   float NumRadialBlurs;
   float UseHDRCalibrationImage;
   float ToneMapLookupTableResolution;
   float HDRDisplaySaturation;
   float ForceSubpixelOffset; // For screenshots of many frames: no dither
}

cbuffer instanceUniforms : register(b0, space1)
{
   float4 PositionToViewTexture; // zw: 1 / size
   float4 VHSParms2;
   float4 VisorRainDropParams0;
   float4 VHSParms0;
   float4 VHSParms1;
   float4 VHSParms3;
   float4 ToneMapParms; // Scene, bloom, dusty bloom, an exposure in place of the automatic one unless it's 0
   float4 Desaturate; // Tint, opacity
   float4 AugmentHighlightFillColor;
   float4 FastTravelScreen;
   float4 FadeColor;
   float UnderwaterBlendRatio;
   float ChromaticAberrationScale;
   float ChromaticAberrationPower;
   float ToneMapFlags; // Bits: 0 the game's HDR, 4 rain
   float FullscreenLumDeltaThreshold;
   float UseColorGrading;
   float VignettePower;
   float VignetteScale;
   float AugmentHighlightFlags;
   float NumScreenOverlayMasks;
   float NumScreenVignettes;
}

cbuffer augmenthighlightcolorsbuffer : register(b13, space1)
{
   float4 AugmentHighlightColors[4];
}

cbuffer screenoverlaymaskparmsbuffer : register(b15, space1)
{
   float4 ScreenOverlayMaskParms[4]; // Packed color (0 ends the list), power, radius, vertical scale
}

cbuffer screenvignetteparmsbuffer : register(b16, space1)
{
   float4 ScreenVignetteParms[3]; // Packed color, scale, power
}

SamplerState LinearRepeatSampler : register(s2, space0);
Texture2D<float4> PostDistortionMap : register(t3, space0);
SamplerState LinearClampSampler : register(s4, space0);
Texture2D<float4> RadialBlurKernelMap : register(t5, space0);
Texture2D<float4> ExposureMap : register(t6, space0);
Texture2D<float4> BloomMap : register(t7, space0);
Texture2D<float4> BloomDustMap : register(t8, space0);
Texture2D<float4> HDRCalibrationImageMap : register(t9, space0);
Texture2D<float4> DepthMap : register(t11, space0);
SamplerState NearestClampSampler : register(s12, space0);
Texture2D<float4> ScreenOverlay0FlowMap : register(t13, space0);
Texture2D<float4> ScreenOverlay0ColorMap : register(t14, space0);
SamplerState ScreenOverlay0ColorMapSampler : register(s15, space0);
Texture2D<float4> ScreenOverlay1FlowMap : register(t16, space0);
Texture2D<float4> ScreenOverlay1ColorMap : register(t17, space0);
SamplerState ScreenOverlay1ColorMapSampler : register(s18, space0);
Texture2D<float4> ScreenOverlay2FlowMap : register(t19, space0);
Texture2D<float4> ScreenOverlay2ColorMap : register(t20, space0);
SamplerState ScreenOverlay2ColorMapSampler : register(s21, space0);

Texture2D<float4> MonoNoise : register(t1, space1);
Texture2D<float4> BlueNoise : register(t2, space1);
Texture2D<float4> RadialBlurMap : register(t3, space1);
Texture2D<float4> ViewColorMap : register(t4, space1); // The scene
Texture2D<float4> ViewColorRainMap : register(t5, space1);
Texture2D<float4> VisorRainDropMap : register(t6, space1);
Texture2D<float4> ChannelBlurMap : register(t7, space1);
Texture2D<float4> LensFlaresMap : register(t8, space1);
StructuredBuffer<float> FullscreenLumScale : register(t9, space1);
Texture3D<float4> ColorGradingLUT : register(t10, space1); // Without UseColorGrading the game's 4x4x4 default: not to be read
[[vk::image_format("r8")]] RWTexture2D<float> ViewStencil : register(u11, space1); // Two pixels in a texel, 4 bits each
Texture2D<float4> AuraSilhouettesMap : register(t12, space1);
Texture2D<float4> FastTravelMap : register(t14, space1);
Texture2D<float4> EMDistortionMap : register(t17, space1);
[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u18, space1);

#include "Includes/ToneCurve.hlsl"

// Not negative, as the game's R11G11B10_FLOAT: its own DLSS writes the 16 bit image itself, and can ring below 0
float3 SampleScene(float2 uv)
{
   return max(0.0, ViewColorMap.SampleLevel(LinearClampSampler, uv, 0.0).rgb);
}

float GetSignedNoise(float2 uv)
{
   return (BlueNoise.SampleLevel(LinearRepeatSampler, uv, 0.0).x - 0.5) * 2.0;
}

float4 UnpackColor(uint packed)
{
   return float4((packed >> uint4(24, 16, 8, 0)) & 255) / 255.0;
}

// ====================== Distortions ======================

// What the retro render modes do to the uv: lower resolutions, a tape's screen
float2 ApplyRenderModeUV(float2 uv)
{
   if (RenderMode == 3)
   {
      uv = floor(uv * float2(320.0, 240.0)) / float2(320.0, 240.0);
   }
   else if (RenderMode == 5)
   {
      uv = uv * 2.0 - 1.0;
      uv *= 1.0 + uv.yx * uv.yx * float2(1.0 / 128.0, 1.0 / 48.0);
      uv = uv * 0.5 + 0.5;
      uv.x += GetSignedNoise(float2(Time, uv.y * 40.0)) * VHSParms2.z * 0.001;
   }
   else if (RenderMode == 6 || RenderMode == 7)
   {
      const float2 blocks = 1.0 / (PositionToViewTexture.zw * 4.0);
      uv = floor(uv * blocks) / blocks;
   }
   return uv;
}

float2 GetDistortedUV(float2 uv)
{
   const float inverseAspect = 1.0 / ViewAspectRatio;
   float2 offset = (PostDistortionMap.SampleLevel(LinearClampSampler, uv, 0.0).xy - 127.0 / 255.0) * 0.02;
   offset.x *= inverseAspect;
   float2 distorted = uv + offset * PostDistortionMap.SampleLevel(LinearClampSampler, uv + offset, 0.0).z;
   [branch] if (UnderwaterBlendRatio > 0.0)
   {
      const float transition = float(UnderwaterBlendRatio < 1.0);
      float2 wave = uv;
      wave.x *= ViewAspectRatio * (1.0 + 0.4 * transition);
      wave.y -= transition * Time * 2.0;
      wave = wave * 6.0 + Time * 1.5;
      float2 shift = float2(sin(wave.x - wave.y) * sin(wave.y), cos(wave.x + wave.y) * cos(wave.y)) * 0.004;
      shift.x *= inverseAspect;
      shift *= 1.0 + transition * 3000.0 * shift.x;
      distorted += shift * UnderwaterBlendRatio;
   }
   return distorted;
}

// ====================== The scene ======================

// The scene, or its blur where the kernel map asks for that
float3 SampleBlurredScene(float2 uv, float separation, bool hasBlur)
{
   float blur = 0.0;
   [branch] if (hasBlur)
   {
      blur = RadialBlurKernelMap.SampleLevel(LinearClampSampler, uv, 0.0).w;
   }
   float3 color = 0.0;
   [branch] if (blur != 0.0)
   {
      color += (RadialBlurMap.SampleLevel(LinearClampSampler, uv + float2(separation, 0.0), 0.0).rgb + RadialBlurMap.SampleLevel(LinearClampSampler, uv - float2(separation, 0.0), 0.0).rgb) * (blur * 0.5);
   }
   [branch] if (blur != 1.0)
   {
      color += (SampleScene(uv + float2(separation, 0.0)) + SampleScene(uv - float2(separation, 0.0))) * ((1.0 - blur) * 0.5);
   }
   return color;
}

float3 GetScene(float2 uv, float2 centered, float radius)
{
   const bool hasBlur = NumRadialBlurs != 0.0 || ScaleableGaussianBlurParms.z != 0.0;
   float3 color;
   [branch] if (ChromaticAberrationScale != 0.0 && RenderMode != 3) // In place of the blur and the double vision, as in the game
   {
      const float2 shift = centered * (ChromaticAberrationScale * pow(max(radius, 1e-6), ChromaticAberrationPower - 1.0)); // The game divides by 0 at the exact center
      color = float3(SampleScene(uv - shift).r, SampleScene(uv).g, SampleScene(uv + shift).b);
   }
   else if (hasBlur || DoubleVision != 0.0)
   {
      const float amount = 0.1 * DoubleVision;
      color = SampleBlurredScene(float2(uv.x * (1.0 - amount) + 0.75 * amount, uv.y), 0.25 * amount, hasBlur);
   }
   else
   {
      color = SampleScene(uv);
   }
   return color;
}

// The tape's bleeding colors and its lines of noise
float3 ApplyVHS(float3 color, float2 uv)
{
   color.rb = lerp(color.rb, ChannelBlurMap.SampleLevel(LinearClampSampler, uv, 0.0).xy, VHSParms0.w);
   const float line_position = 0.5 - frac(uv.y * 0.1 + FrameNumber.x * 0.003);
   const float squared = line_position * line_position;
   const float opacity = VHSParms1.z * 10.0 * saturate(squared * squared * squared * squared) * 10.0;
   const float strength = VHSParms1.y * lerp(0.6, 1.0, GetSignedNoise(Time * float2(0.02, 0.0312))) * saturate(uv.y - 0.66);
   const float shift = GetSignedNoise(float2(Time * 0.225, uv.y * VHSParms3.x * 100.0)) * strength + GetSignedNoise(float2(FrameNumber.x * 0.76, uv.y * 25.0)) * strength;
   const float separation = min(shift * 0.5 + 0.002, 0.01) * VHSParms1.w;
   const float x = uv.x - shift;
   const float3 shifted = float3(SampleScene(float2(x - separation, uv.y)).r, SampleScene(float2(x, uv.y)).g, SampleScene(float2(x + separation, uv.y)).b);
   return lerp(color, shifted, saturate(opacity));
}

// ====================== Effects ======================

// A node of the LUT, in the encoding its coordinates have
float3 LoadEncodedColorGradingNode(int3 node)
{
   return sqrt(sqrt(max(0.0, ColorGradingLUT.Load(int4(node, 0)).rgb)));
}

// Tetrahedral, blended in the coordinates' encoding: a neutral LUT changes nothing. The game's blend of linear values is brighter between nodes.
float3 InterpolateColorGradingLUT(float3 color)
{
   const int last = int(ToneMapLookupTableResolution) - 1;
   const float3 position = sqrt(sqrt((color > 0.0 ? min(color, 100.0) : 0.0) / 100.0)) * float(last); // NaN is 0 too
   const int3 node = min(int3(position), last - 1); // At 100 the fractions are 1
   const float3 fraction = position - float3(node);
   // From the node to the opposite one, along the axis of the largest fraction first. Where two are equal, the node between them has no weight.
   const float3 isLarger = step(fraction.yzx, fraction);
   const int3 first = int3(min(isLarger, 1.0 - isLarger.zxy));
   const int3 second = int3(max(isLarger, 1.0 - isLarger.zxy));
   const float largest = max3(fraction);
   const float smallest = min3(fraction);
   const float middle = max(min(fraction.x, fraction.y), min(max(fraction.x, fraction.y), fraction.z));
   float3 graded = LoadEncodedColorGradingNode(node) * (1.0 - largest);
   graded += LoadEncodedColorGradingNode(node + first) * (largest - middle);
   graded += LoadEncodedColorGradingNode(node + second) * (middle - smallest);
   graded += LoadEncodedColorGradingNode(node + 1) * smallest;
   graded *= graded;
   return graded * graded;
}

// By a scene value up to 100. The game's own read, with its noise on the coordinates, only for the vanilla picture.
float3 ApplyColorGradingLUT(float3 color, uint2 pixel)
{
   [branch] if (TONEMAP_TYPE >= 1)
   {
      return InterpolateColorGradingLUT(color);
   }
   float noise = frac(BlueNoise.Load(int3(pixel & 511, 0)).x + float(uint(FrameNumber.x) % 8) * 1.618034);
   noise = (noise - 0.5) / 255.0;
   const float size = ToneMapLookupTableResolution;
   const float3 uvw = saturate(sqrt(sqrt(color / 100.0)) * ((size - 1.0) / size) + 0.5 / size);
   return ColorGradingLUT.SampleLevel(LinearClampSampler, max(0.0, uvw + noise), 0.0).rgb;
}

// The enemies and items that some modes point out: a gray world, silhouettes, plain colors
float3 ApplyHighlights(float3 color, uint2 pixel, float2 uv, uint flags)
{
   const uint stencil = (uint(ViewStencil[uint2(pixel.x >> 1, pixel.y)] * 255.0) >> ((pixel.x & 1) * 4)) & 15;
   const uint group = stencil & 7;
   const bool onlyOthers = (flags & 8) != 0;
   color = lerp(color, Desaturate.rgb * dot(color, BT709Weights), Desaturate.w * float(!onlyOthers || group == 0 || group == 6));
   [branch] if ((flags & 4) != 0 && group == 0)
   {
      const float4 aura = AuraSilhouettesMap.SampleLevel(LinearClampSampler, uv, 0.0);
      color = color * (1.0 - aura.a) + aura.rgb;
   }
   if (group >= 1 && group <= 4)
   {
      color = AugmentHighlightColors[group - 1].rgb;
   }
   return lerp(color, AugmentHighlightFillColor.rgb, float((stencil & 8) != 0) * AugmentHighlightFillColor.w);
}

// From the camera, in the world's axes
float3 GetPosition(float2 uv)
{
   const float depth = 1.0 - DepthMap.SampleLevel(NearestClampSampler, uv, 0.0).x;
   const float3 direction = float3(FrustumVecTL_X, FrustumVecTL_Y, FrustumVecTL_Z) + float3(FrustumVecDirX_X, FrustumVecDirX_Y, FrustumVecDirX_Z) * uv.x + float3(FrustumVecDirY_X, FrustumVecDirY_Y, FrustumVecDirY_Z) * uv.y;
   return direction * (ProjectionMatrixZ.w / (saturate(depth) + ProjectionMatrixZ.z));
}

// A wave that draws a grid over the world. The game read the neighbors from its subgroup, 1 and 8 lanes away: the other pixel of a pair in x and y.
float3 ApplyPing(float3 color, float2 uv, uint2 pixel)
{
   static const float CellSize = 0.25;
   static const float LineWidth = 0.02;
   const float2 neighbor = (1.0 - 2.0 * float2(pixel & 1)) * PositionToViewTexture.zw;
   const float3 fromCamera = GetPosition(uv);
   const float3 dx = GetPosition(uv + float2(neighbor.x, 0.0)) - fromCamera;
   const float3 dy = GetPosition(uv + float2(0.0, neighbor.y)) - fromCamera;
   const float3 position = fromCamera + float3(GlobalViewOrigin_X, GlobalViewOrigin_Y, GlobalViewOrigin_Z);

   const float3 sharpness = max(0.0, (1.0 / sqrt(dx * dx + dy * dy) - 2.0 / CellSize) * 1.2);
   float3 lines = saturate(0.5 + sharpness * ((0.5 * LineWidth / CellSize - abs(frac(position / CellSize) - 0.5)) * CellSize));
   const float3 normal = normalize(cross(dx, dy));
   lines *= max(0.0, (sqrt(1.0 - normal * normal) - 0.2) / 0.8);

   const float distance = length(position - PingParms.xyz);
   const float ahead = distance - PingParms.w;
   float opacity = 1.0 - saturate(-ahead / 5.0) * (1.0 - max3(lines));
   const float front = saturate(1.0 + min((ahead + 5.0) / 20.0, -ahead / 0.1));
   opacity *= front * front;
   opacity *= saturate((length(fromCamera) - 1.0) / 4.0) * saturate((5000.0 - distance) / 4000.0);
   return lerp(color, float3(1.0, 0.32, 0.0), opacity);
}

float3 ApplyFastTravel(float3 color, float2 uv)
{
   const float phase = frac(Time);
   const float2 flow = FastTravelMap.SampleLevel(LinearClampSampler, uv, 0.0).xy * 2.0 - 1.0;
   const float first = FastTravelMap.SampleLevel(LinearClampSampler, uv + flow * phase, 0.0).z;
   const float second = FastTravelMap.SampleLevel(LinearClampSampler, uv + flow * frac(Time + 0.5), 0.0).z;
   return lerp(color, lerp(first, second, saturate(abs(1.0 - phase / 0.5))) * FastTravelScreen.rgb, saturate(FastTravelScreen.w));
}

// The frames around the screen. "mask": what the overlays below are cut out with. Returns what is drawn over them.
float4 GetOverlayMasks(float2 uv, out float4 mask)
{
   static const float BlockSize = 1.0 / 24.0;
   float4 frame = 0.0;
   mask = 0.0;
   [branch] if (NumScreenOverlayMasks <= 0.0)
   {
      return frame;
   }
   float2 position = abs(uv * 2.0 - 1.0);
   position.x = max(0.0, 1.0 - (1.0 - position.x) * ViewAspectRatio);
   const float2 block = (floor(position / BlockSize) + 0.5) * BlockSize;
   bool ended = false;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const float4 parms = ScreenOverlayMaskParms[i];
      ended = ended || GetFlags(parms.x) == 0;
      [branch] if (!ended)
      {
         const float power = parms.y;
         const float radius = pow(pow(position.x, power) + pow(position.y * parms.w, power), 1.0 / power);
         float4 color = UnpackColor(GetFlags(parms.x));
         color.rgb = gamma_sRGB_to_linear(color.rgb, GCT_NONE);
         color.a *= min(1.0, radius * 5.0);
         const float width = 1.0 + saturate(2.0 - power) * (sqrt(2.0) - 1.0);
         const float edge = (radius - parms.z) / width;

         float glow = max(0.0, 1.0 - max(edge / 0.3, -edge / 0.4));
         glow *= glow;
         glow *= glow;
         const float opacity = (glow * 0.5 + saturate(1.2 - abs(edge) * 50.0)) * color.a;
         frame.a = (1.0 - opacity) * frame.a + opacity;
         frame.rgb = frame.rgb * (1.0 - opacity) + color.rgb * opacity;
         const float blockRadius = pow(pow(block.x, power) + pow(block.y * parms.w, power), 1.0 / power);
         frame.rgb += color.rgb * (max(0.0, 1.0 - abs((blockRadius - parms.z) / width) / 0.055) * color.a);

         float inside = max(0.0, 1.0 - max(edge / 0.02, -edge / (0.6 + max(0.0, power - 8.0) * 0.25)));
         inside *= inside;
         inside *= inside;
         inside *= color.a;
         mask.a = (1.0 - inside) * mask.a + inside;
         mask.rgb = mask.rgb * (1.0 - inside) + color.rgb * inside;
      }
   }
   return frame;
}

// A texture over the screen that can flow: blood, frost... "parms0": edge scale, edge power, flow's period and strength. "parms1": tiling, whether
// the mask cuts it, brightness (negative: the texture is an opacity alone).
float3 ApplyScreenOverlay(float3 color, float2 uv, float radius, float4 mask, float4 tint, float4 parms0, float4 parms1, Texture2D<float4> flowMap, Texture2D<float4> colorMap, SamplerState colorSampler)
{
   [branch] if (tint.w == 0.0)
   {
      return color;
   }
   float4 overlay;
   [branch] if (parms0.w != 0.0)
   {
      const float phase = frac(Time / parms0.z);
      const float3 flowSample = flowMap.SampleLevel(LinearClampSampler, uv, 0.0).xyw;
      float2 flow = (flowSample.xy * 2.0 - 1.0) * (parms0.w * flowSample.z);
      flow.x /= ViewAspectRatio;
      const float4 first = colorMap.SampleLevel(colorSampler, (uv - flow * (phase - 0.5)) * parms1.xy, 0.0);
      const float4 second = colorMap.SampleLevel(colorSampler, (uv - flow * (frac(0.5 + Time / parms0.z) - 0.5)) * parms1.xy, 0.0);
      overlay = lerp(first, second, abs(1.0 - 2.0 * phase));
   }
   else
   {
      overlay = colorMap.SampleLevel(colorSampler, uv * parms1.xy, 0.0);
   }
   overlay = parms1.w < 0.0 ? float4(1.0, 1.0, 1.0, overlay.x) : overlay;
   overlay.a *= min(1.0, parms0.x * pow(2.0 * radius, parms0.y)) * abs(tint.w);
   overlay.rgb *= tint.rgb * abs(parms1.w) * overlay.a;
   if (parms1.z != 0.0)
   {
      overlay *= mask;
   }
   return color * (1.0 - float(tint.w > 0.0) * overlay.a) + overlay.rgb;
}

// ====================== The retro render modes' colors ======================

float3 ApplyRenderModeGrade(float3 color, float2 uv)
{
   float edges = 0.0;
   float saturation = 1.0;
   float brightness = 2.0;
   float contrast = 1.01;
   if (RenderMode == 1)
   {
      saturation = 0.75;
   }
   else if (RenderMode == 2)
   {
      edges = 1.0;
      saturation = 0.8;
      brightness = 2.5;
      contrast = 1.015;
      color *= float3(0.8, 0.9, 1.0);
   }
   else if (RenderMode == 4)
   {
      saturation = 0.0;
      brightness = 1.0;
      contrast = 1.0;
   }
   else // 5
   {
      edges = 1.0;
      saturation = 0.7;
      contrast = VHSParms1.x;
   }
   color *= smoothstep(0.1, 0.7, 1.0 - length(uv - 0.5) * edges);
   color = lerp(dot(color, BT709Weights), color, saturation) * brightness;
   return max(0.0, lerp(0.5, color, contrast));
}

// Mode 7: five shades of green
float3 ApplyGreenPalette(float3 color)
{
   static const float3 Palette[5] = {float3(15, 56, 15) / 255.0, float3(48, 98, 48) / 255.0, float3(139, 172, 15) / 255.0, float3(155, 188, 15) / 255.0, float3(202, 220, 159) / 255.0};
   const float level = saturate(dot(linear_to_sRGB_gamma(linear_to_sRGB_gamma(color, GCT_NONE), GCT_NONE), BT709Weights)); // Encoded twice, as in the game
   return gamma_sRGB_to_linear(Palette[int((level - 0.01) * 5.0)] * saturate(floor(level * 8.0) / 8.0 + 0.3), GCT_NONE);
}

// Mode 6: a few values of HSV's coordinates
float3 ApplyPosterize(float3 color)
{
   const float4 p = color.g >= color.b ? float4(color.gb, 0.0, -1.0 / 3.0) : float4(color.bg, -1.0, 2.0 / 3.0);
   const float4 q = color.r >= p.x ? float4(color.r, p.yzx) : float4(p.xyw, color.r);
   const float range = q.x - min(q.w, q.y);
   float3 hsv = float3(abs(q.z + (q.w - q.y) / (6.0 * range + 1e-4)), range / (q.x + 1e-4), q.x);
   hsv.x = floor(hsv.x * 8.0) / 8.0 + 0.0625;
   hsv.y = lerp(floor(hsv.y * 4.0) / 4.0 + 0.125, 0.9, 0.4);
   hsv.z *= 1.4;
   return lerp(1.0, saturate(abs(frac(hsv.x + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0), hsv.y) * hsv.z;
}

float3 ApplyRenderModeColors(float3 color, float2 uv)
{
   [branch] if (RenderMode == 1 || RenderMode == 2 || RenderMode == 4 || RenderMode == 5)
   {
      color = ApplyRenderModeGrade(color, uv);
   }
   [branch] if (RenderMode == 5) // The tape's grain
   {
      const float2 noiseUV = float2(uv.x * ViewAspectRatio, uv.y) + float2(int2(RandomInt.xy) & 1023) / 1023.0;
      const float noise = saturate(MonoNoise.SampleLevel(LinearRepeatSampler, noiseUV * 4.3, 0.0).x) * saturate(MonoNoise.SampleLevel(LinearRepeatSampler, noiseUV * 0.073, 0.0).x + 0.65);
      color *= lerp(1.0, noise, VHSParms2.y);
   }
   else if (RenderMode == 7)
   {
      color = ApplyGreenPalette(color);
   }
   else if (RenderMode == 6)
   {
      color = ApplyPosterize(color);
   }
   return color;
}

// The game's: a 4x4 ordered dither that changes with the frame, one step of 8 bits each way
float GetDither(uint2 pixel)
{
   if (ForceSubpixelOffset != 0.0)
   {
      return 0.0;
   }
   pixel &= 3;
   const uint rows = (pixel.x >> 1) != 0 ? 1500172770u : 2068378560u;
   const uint level = ((rows >> ((pixel.y + ((pixel.x & 1) << 2)) << 2)) + uint(FrameNumber.x)) & 15;
   return (float(level) / 16.0 * 2.0 - 1.0) / 255.0;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const float2 screenUV = (float2(id.xy) + 0.5) * PositionToViewTexture.zw;
   const float2 centered = screenUV - 0.5;
   const float radius = length(centered);
   const float2 uv = ApplyRenderModeUV(screenUV); // Of the effects that stay in place
   const float2 sceneUV = GetDistortedUV(uv);

   float3 color = GetScene(sceneUV, centered, radius);
   [branch] if ((GetFlags(ToneMapFlags) & 16) != 0)
   {
      float4 rain = ViewColorRainMap.SampleLevel(LinearClampSampler, sceneUV, 0.0);
      rain.rgb /= 1.0 - 0.99 * max3(rain.rgb);
      color = color * (1.0 - rain.a) + rain.rgb;
   }
   [branch] if (VisorRainDropParams0.x > 0.0)
   {
      const float4 drops = VisorRainDropMap.SampleLevel(LinearClampSampler, uv, 0.0);
      color = lerp(color, drops.rgb, saturate(drops.a));
   }
   [branch] if (RenderMode == 5)
   {
      color = ApplyVHS(color, uv);
   }

   const float exposure = (ToneMapParms.w != 0.0 ? ToneMapParms.w : ExposureMap.SampleLevel(LinearClampSampler, 0.5, 0.0).x) * LumaSettings.GameSettings.Exposure;
   float3 bloom = BloomMap.SampleLevel(LinearClampSampler, sceneUV, 0.0).rgb * LumaSettings.GameSettings.BloomIntensity;
   const float3 flares = LensFlaresMap.SampleLevel(LinearClampSampler, sceneUV, 0.0).rgb;
   const float3 dust = BloomDustMap.SampleLevel(LinearRepeatSampler, uv * 1.4 * float2(1.0, 1.0 / ViewAspectRatio), 0.0).rgb;
   [branch] if (FullscreenLumDeltaThreshold > 0.0)
   {
      const float scale = FullscreenLumScale[1];
      color *= scale;
      bloom *= scale;
   }
   color += bloom * dust * ToneMapParms.z;
   color += flares * (dust * 0.5 + 0.5) * 0.1;
   color = (color * ToneMapParms.x + bloom * ToneMapParms.y) * exposure;
   [branch] if (UseHDRCalibrationImage > 0.0)
   {
      color = HDRCalibrationImageMap.SampleLevel(LinearClampSampler, sceneUV, 0.0).rgb;
   }

   color = color > 1e6 ? 1e6 : color; // An infinite channel would make the blends below and the curve NaN. NaN stays, for the black it ends as.

   const float grading = LumaSettings.GameSettings.ColorGradingIntensity;
   [branch] if (UseColorGrading > 0.0)
   {
      color = lerp(color, ApplyColorGradingLUT(color, id.xy), grading);
   }
   color = lerp(color, VignetteColor.rgb, saturate(pow(radius, VignettePower) * VignetteScale) * LumaSettings.GameSettings.VignetteIntensity);
   const uint highlightFlags = GetFlags(AugmentHighlightFlags);
   [branch] if ((highlightFlags & 7) != 0)
   {
      color = ApplyHighlights(color, id.xy, uv, highlightFlags);
   }
   [branch] if (PingParms.w > 0.0)
   {
      color = ApplyPing(color, sceneUV, id.xy);
   }
   [branch] if (FastTravelScreen.w != 0.0)
   {
      color = ApplyFastTravel(color, uv);
   }

   float4 mask;
   const float4 frame = GetOverlayMasks(uv, mask);
   color = ApplyScreenOverlay(color, uv, radius, mask, ScreenOverlay0TintColor, ScreenOverlay0Parms0, ScreenOverlay0Parms1, ScreenOverlay0FlowMap, ScreenOverlay0ColorMap, ScreenOverlay0ColorMapSampler);
   color = ApplyScreenOverlay(color, uv, radius, mask, ScreenOverlay1TintColor, ScreenOverlay1Parms0, ScreenOverlay1Parms1, ScreenOverlay1FlowMap, ScreenOverlay1ColorMap, ScreenOverlay1ColorMapSampler);
   color = ApplyScreenOverlay(color, uv, radius, mask, ScreenOverlay2TintColor, ScreenOverlay2Parms0, ScreenOverlay2Parms1, ScreenOverlay2FlowMap, ScreenOverlay2ColorMap, ScreenOverlay2ColorMapSampler);
   color = color * (1.0 - frame.a) + frame.rgb;
   const int vignettes = int(NumScreenVignettes);
   [unroll] for (int i = 0; i < 3; i++) // Damage and the like: "VignetteIntensity" leaves them
   {
      [branch] if (i < vignettes)
      {
         const float4 parms = ScreenVignetteParms[i];
         color = lerp(color, gamma_sRGB_to_linear(UnpackColor(GetFlags(parms.x)).rgb, GCT_NONE), saturate(pow(radius, parms.z) * parms.y));
      }
   }
   [branch] if (EMInterference.x > 0.0)
   {
      const float3 interference = EMDistortionMap.SampleLevel(LinearClampSampler, uv * 1.3 + floor(Time * float2(15.0, 20.0)) * 0.3, 0.0).rgb;
      color = lerp(color, interference, saturate(EMInterference.x)) * float3(1.0, 0.2, 0.1);
   }
   color = lerp(color, FadeColor.rgb, saturate(FadeColor.w));
   color = ApplyRenderModeColors(max(0.0, color), uv);

   const float4 filter = lerp(1.0, ColorCorrectionFilter, grading);
   color = max(0.0, lerp(dot(color, BT709Weights), color * filter.rgb, filter.w));

   const float3 code = linear_to_sRGB_gamma(ToneCurve(color) * ToneCurveScale, GCT_NONE);
   const bool isExtended = TONEMAP_TYPE >= 1;
   float3 canvas = isExtended ? DisplayMap(code, color) : code;
   if (RenderMode == 3)
   {
      canvas = floor(canvas * 16.0) / 16.0;
   }
   if (!isExtended)
   {
      canvas = max(0.0, canvas + GetDither(id.xy));
   }
   Target[id.xy] = float4(canvas, isExtended ? EXTENDED_CANVAS_ALPHA : 1.0);
}
