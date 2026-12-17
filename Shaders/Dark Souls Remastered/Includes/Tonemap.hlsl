// The five tonemap variants (Fil_HDR_*: linear scene -> gamma 2.2 encoded BGRA8 canvas that FXAA, the UI and the present read) and
// the present: the vanilla curves, their HDR extension, the encoded-space grade, the film grain and the canvas encode they share.
#ifndef LUMA_DSR_TONEMAP
#define LUMA_DSR_TONEMAP

// Include after the game's "Common.hlsl"
#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, EncodeGammaCanvas, MacLeodBoynton
#include "../../Includes/Tonemap.hlsl"               // Tonemap_Uncharted2_Eval, Uncharted2::Tonemap_Uncharted2_Extended

// fxc flags the early return of "MacLeodBoynton::SolvePurity()" as an uninitialized result (X4000). It comes at code generation, so
// it stays off for the whole shader.
#pragma warning(disable : 4000)

// 1 = extended tonemap (HDR display map, or a rolloff to 1 on SDR displays), 0 = vanilla clamped SDR.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// The variants' common $Globals (b0, the same layout in all four that read it); only the read registers are declared.
cbuffer _Globals : register(b0)
{
   float4 DL_FREG_054 : packoffset(c54);   // x exposure key, y Hable white W, zw Hable E, F
   float4 DL_FREG_055 : packoffset(c55);   // Hable A, B, C, D
   float4 DL_FREG_056 : packoffset(c56);   // x bloom weight, y t3 weight, zw adapted luminance clamp (z alone: fixed adapted luminance or scene scale)
   float4 DL_FREG_057 : packoffset(c57);   // x operator: 0 Hable, 1 Reinhard, 2 extended Reinhard
   float4x4 DL_FREG_062 : packoffset(c62); // affine grade of the encoded color, w = 1
   float4 DL_FREG_068 : packoffset(c68);   // x film grain strength
   float4 DL_FREG_071 : packoffset(c71);   // y bloom weight where the bloom alpha (depth factor) is 1
}

// HDR displays get the extended tonemap and its display map, SDR displays the vanilla curve with a shoulder for its clamps
bool IsHdr()
{
   return TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1;
}

// The vanilla Hable (Uncharted 2) curve, normalized to the white W (unclamped: the original saturates after it)
float3 Hable(float3 x, float4 abcd, float2 ef, float white)
{
   return Tonemap_Uncharted2_Eval(x, abcd.x, abcd.y, abcd.z, abcd.w, ef.x, ef.y) / Tonemap_Uncharted2_Eval(white, abcd.x, abcd.y, abcd.z, abcd.w, ef.x, ef.y).x;
}

// The auto exposure's scene multiplier: the key over the adapted luminance, by the "Exposure" setting. FSR's exposure too
// (Luma_DSR_SRExposure.hlsl).
float ExposureScale(float adaptedLuminance)
{
   return DL_FREG_054.x / (adaptedLuminance + 0.0001) * LumaSettings.GameSettings.Exposure;
}

// Hable above its inflection point (second derivative root, the toe/shoulder boundary) continues along its tangent there: the
// convex toe and the linear part stay vanilla ("vanilla": "Hable()" of the same input), the shoulder's compression is removed.
float3 HableExtended(float3 x, float3 vanilla, float4 abcd, float2 ef, float white)
{
   return Uncharted2::Tonemap_Uncharted2_Extended(x, true, vanilla, 0, 0.0, 0, white, abcd.x, abcd.y, abcd.z, abcd.w, ef.x, ef.y);
}

// The vanilla Reinhard operators on BT.709 relative luminance Y (floored at 1e-4), scaling the RGB: Y (1 + Y / W^2) / (1 + Y)
// ("inverseWhiteSquared" 0: plain Y / (1 + Y)). "extend": the curve continues along its tangent above mid gray (both are concave
// from 0, so there is no inflection to pivot on).
float3 LuminanceReinhard(float3 color, float inverseWhiteSquared, bool extend)
{
   const float y = max(dot(color, float3(0.212672904, 0.715152204, 0.0721750036)), 0.0001);
   float mapped = y * (1.0 + y * inverseWhiteSquared) / (1.0 + y);
   [branch] if (extend && y > MidGray)
   {
      const float pivotMapped = MidGray * (1.0 + MidGray * inverseWhiteSquared) / (1.0 + MidGray);
      const float pivotSlope = (1.0 + MidGray * (2.0 + MidGray) * inverseWhiteSquared) / sqr(1.0 + MidGray);
      mapped = pivotMapped + pivotSlope * (y - MidGray);
   }
   return color * mapped / y;
}

// The original's affine grade of the encoded color (cb0[62..64] rows of a dp4 with w = 1), by "ColorGradingIntensity"
float3 ApplyColorGrading(float3 encoded)
{
   return lerp(encoded, mul(float4(encoded, 1.0), DL_FREG_062).xyz, LumaSettings.GameSettings.ColorGradingIntensity);
}

// The original's film grain on the encoded SDR color (and alpha, where a variant has it): the noise texture (t2) blends in screen
// where it is <= 0.5, multiply above, by c68.x. The HDR color and its hue reference (see "TonemapToCanvas") get the same offset, so
// they stay equal where they were.
void ApplyFilmGrain(float4 grain, inout float4 sdr, inout float3 hdr, inout float3 hueReference)
{
   const float4 blended = grain <= 0.5 ? 1.0 - 2.0 * (1.0 - grain) * (1.0 - sdr) : 2.0 * grain * sdr;
   const float4 grained = lerp(sdr, blended, DL_FREG_068.x);
   const float3 offset = grained.rgb - sdr.rgb;
   hdr += offset;
   hueReference += offset;
   sdr = grained;
}

void ApplyFilmGrain(float4 grain, inout float4 sdr, inout float3 hdr)
{
   float3 unused = 0.0;
   ApplyFilmGrain(grain, sdr, hdr, unused);
}

// Luma's film grain by "FilmGrainIntensity", on the linear scene before its display map, which then keeps the peak: RenoDX's
// monochromatic "ApplyFilmGrain". New noise per pixel and frame scales the RGB (so the hue stays) by Bartleson's graininess of a film
// density of 3 at paper white: the most near black, none from about paper white up. The game's own grain (t2) has strength 0 where seen.
float3 ApplyLumaFilmGrain(float3 color, float2 uv)
{
   [branch] if (LumaSettings.GameSettings.FilmGrainIntensity > 0.0)
   {
      const float density = 3.0 * max(0.0, GetLuminance(color));
      const float graininess = pow(10.0, 0.88 - 0.736 * density - 0.003 * pow(density, 7.6));
      const float noise = NRand3(uv, frac(LumaSettings.FrameIndex / 1337.7331) + 0.5).x * 2.0 - 1.0;
      color *= 1.0 + noise * graininess * 0.05 * LumaSettings.GameSettings.FilmGrainIntensity; // 1 = RenoDX's default strength
   }
   return color;
}

// The encoded (gamma 2.2) tonemap output to the canvas. HDR ("IsHdr"): the extended output, linear BT.709 (1 = paper white), goes
// through the display map; below 0 it stays clipped as the UNORM store did. SDR displays: the variants don't extend the operators, so
// "hdrEncoded" is the vanilla output without its clamps, which rolls off to 1 from 0.8 in place of the two clips
// ("GammaCanvasDisplayMapSDR"). TONEMAP_TYPE 0: the vanilla output, clamped as the UNORM store did.
// The canvas stays in gamma space (POST_PROCESS_SPACE_TYPE 0), so the UI blends onto it like vanilla. Not dithered here: SMAA and
// RCAS filter it, the present (Present_0xAB7CF260.ps_5_0.hlsl) dithers last (RCAS-5).
// "hueReferenceEncoded" (HDR only): the vanilla per-channel curve without its clamp (Hable, graded as the output). Its shoulder turns
// bright colors (fire toward yellow) from the pivot up, which the extended curve's tangent doesn't: the HDR color takes the reference's
// MacLeod-Boynton hue in full, and its purity by "HighlightsDesaturation". Where the two are equal (below the pivot, and the operators
// on relative luminance, which pass the HDR color) the display map's synthetic reference stays, for the vanilla clamp's turn alone.
float3 TonemapToCanvas(float3 sdrEncoded, float3 hdrEncoded, float3 hueReferenceEncoded, float2 uv)
{
   float3 displayLinear;
   [branch] if (IsHdr())
   {
      float3 hdrLinear = gamma_to_linear(hdrEncoded, GCT_POSITIVE);
      float hueEmulation = 1.0;
      float highlightsDesaturation = LumaSettings.GameSettings.HighlightsDesaturation;
      [branch] if (any(hdrEncoded != hueReferenceEncoded))
      {
         const float3 reference2020 = BT709_To_BT2020(gamma_to_linear(hueReferenceEncoded, GCT_POSITIVE));
         hdrLinear = BT2020_To_BT709(MacLeodBoynton::HueAndPurityEmulationBT2020(BT709_To_BT2020(hdrLinear), reference2020, 1.0, highlightsDesaturation));
         hueEmulation = 0.0;
         highlightsDesaturation = 0.0;
      }
      displayLinear = GammaCanvasDisplayMap(ApplyLumaFilmGrain(hdrLinear, uv), LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, highlightsDesaturation, hueEmulation);
   }
   else if (TONEMAP_TYPE >= 1)
   {
      displayLinear = GammaCanvasDisplayMapSDR(ApplyLumaFilmGrain(gamma_to_linear(hdrEncoded, GCT_POSITIVE), uv));
   }
   else
   {
      displayLinear = gamma_to_linear(saturate(sdrEncoded));
   }
   return EncodeGammaCanvas(displayLinear, 0.0, false);
}

#endif // LUMA_DSR_TONEMAP
