// The two grades that write the gamma-encoded canvas (TdToneMapping, and GammaCorrection when the TdTonemapping system setting is
// off): the original's pow, the HDR display map and the canvas encode they share.
#ifndef LUMA_MIRRORS_EDGE_TONEMAP
#define LUMA_MIRRORS_EDGE_TONEMAP

// clang-format off
#include "../../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap, EncodeGammaCanvas
#include "GameBindings.hlsl" // DgvConstants, PsConstants
// clang-format on

// 1 = HDR, 0 = vanilla clamped SDR.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// HDR displays get the extended grade and its display map, SDR displays keep the vanilla clamped grade
bool IsHdrTd()
{
   return TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1;
}

// The original's pow: |x| floored at 1e-4, dgVoodoo's guarded log.
float3 PowTd(float3 base, float3 exponent)
{
   const float3 b = max(abs(base), 0.0001);
   return exp2(exponent * float3(DgVoodooLog2(b.x), DgVoodooLog2(b.y), DgVoodooLog2(b.z)));
}

// A grade's gamma-space output to the canvas. "hdr" ("IsHdrTd"): the extended (unclipped) grade, linear BT.709 (1 = paper white),
// goes through the display map (see "GammaCanvasDisplayMap"). The canvas stays in gamma space (POST_PROCESS_SPACE_TYPE 0), so the
// HUD blends onto it like vanilla.
float3 GradeToTdCanvas(float3 gradeGamma, bool hdr, float2 uv)
{
   float3 displayLinear = gamma_to_linear(gradeGamma);
   [branch] if (hdr)
   {
      displayLinear = GammaCanvasDisplayMap(displayLinear, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation);
   }
   return EncodeGammaCanvas(displayLinear, uv, LumaSettings.GameSettings.Dithering > 0.5);
}

#endif // LUMA_MIRRORS_EDGE_TONEMAP
