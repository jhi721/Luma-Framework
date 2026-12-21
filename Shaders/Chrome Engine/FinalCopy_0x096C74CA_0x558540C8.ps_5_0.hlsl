// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): the copies that end on the swapchain.
// 0x096C74CA, copy.mat and copy_srgb.mat (same PS): a generic point copy. copy_srgb is the exclusive fullscreen final copy
// 1_RGBA8_SRGB_A -> back buffer, but the SMAA T2x history copy (SRGB_A -> SRGB_PRV_A) and many other passes share it.
// 0x558540C8, copy_gamma_win.mat: the windowed final copy 1_RGBA8_SRGB_A -> back buffer, with the game's brightness exponent.
// main.cpp sets LumaData.CustomData1 = 1 when the render target is a swapchain back buffer: only then is the frame (scene + world
// item highlights, linear, 1 = paper white) display mapped and pre-scaled for the UI drawn after it. Every other draw stays the
// vanilla copy.
// clang-format off
#include "Includes/Common.hlsl"
#include "../Includes/ExpandedBT709Reinhard.hlsl"
#include "../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMapSDR
// clang-format on

Texture2D<float4> s_tex : register(t0); // 1_RGBA8_SRGB_A (frame + UI) on the final copy
SamplerState s_tex_sampler : register(s0);

#if _558540C8
cbuffer CONST : register(b0)
{
   float4 gamma : packoffset(c0); // x = GAMMA (user brightness exponent)
}
#endif

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   float4 color = s_tex.SampleLevel(s_tex_sampler, uv, 0);
   o0.a = color.a;
   [branch] if (LumaData.CustomData1 == 0)
   {
#if _558540C8
      o0.rgb = pow(abs(color.rgb), gamma.x);
#else
      o0.rgb = color.rgb;
#endif
      return;
   }

   // A NaN from any unreplaced pass would survive the display map and reach the display
   float3 rgb = IsNaN_Strict(color.rgb) ? 0.0 : max(0.0, color.rgb);
#if TONEMAP_TYPE <= 0
   // Vanilla: the 8 bit back buffer clipped the frame
   rgb = saturate(rgb);
#if _558540C8
   rgb = pow(rgb, gamma.x);
#endif
#else
   // The windowed brightness exponent is skipped: on a frame above 1 it would move the highlights against the peak, and the exclusive
   // fullscreen path (hardware gamma ramp) is patched out too (main.cpp "GammaRampPatch").
   // Contrast and saturation ran in the tonemap (scene only).
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      // Clipped at 0 above, as the map needs
      const float paperWhite = max(GamePaperWhiteNits, 1.0); // The peak can't go below paper white (the curve needs it above 0.18)
      const float peak = max(PeakWhiteNits, paperWhite) / paperWhite;
      rgb = ReinhardExpandedBT709(rgb, peak);
   }
   else
   {
      rgb = GammaCanvasDisplayMapSDR(rgb);
   }
#endif
   // UI_DRAW_TYPE 2: the UI blends onto this canvas, which the composition scales by UI Paper White
   rgb *= GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true);
   [branch] if (LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(rgb, uv, false, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
   }
   o0.rgb = max(0.0, rgb);
}
