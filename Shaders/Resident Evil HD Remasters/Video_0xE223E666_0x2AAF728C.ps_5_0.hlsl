// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings (VideoAutoHDR*) before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The WMV movies' Y'CbCr -> R'G'B' (blob 3a215602b819, both games; dgVoodoo 2.87.6 -> 0xE223E666, 2.81.3 -> 0x2AAF728C), into the movie
// texture (RGBA8 1920x1080, upgraded to fp16 by main.cpp) that ImagePlane (0x209B7B3A) draws onto the output canvas as sqrt(t0² * c1),
// after the outer clip's display map. Transcribed from the translated disassembly: BT.601 limited range, the sRGB EOTF, then sqrt (the
// game's 2.0 power encoding). Then the vanilla clamp, which the RGBA8 texture gave, and a light PumboAutoHDR on the canvas' display
// linear (gamma 2.2, 1 = UI paper white: UI_DRAW_TYPE 2), as in Bayonetta.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo's texture format emulation masks, one (and, or) pair per sampler, s0 at 44/45
}

Texture2D<float4> t0 : register(t0); // Y'
Texture2D<float4> t1 : register(t1); // Cb
Texture2D<float4> t2 : register(t2); // Cr

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

void main(DGV_MAIN_SIGNATURE)
{
   const float y_prime = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).w - 0.0625;
   const float cb = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]).w - 0.5;
   const float cr = ApplyDgvMask(t2.Sample(s2_s, v5.xy), cb3[48], cb3[49]).w - 0.5;
   float3 rgb;
   rgb.r = y_prime * 1.164 + cr * 1.596;
   rgb.g = y_prime * 1.164 + (cb * -0.391 - cr * 0.813);
   rgb.b = y_prime * 1.164 + cb * 2.018;

   // Vanilla's result through the RGBA8 texture: the clamped R'G'B' (the clamp also keeps the EOTF off negative values). The game's
   // sRGB EOTF takes its linear segment below the encoded side's 0.003131 (the standard's linear side threshold), not below 0.04045.
   rgb = saturate(rgb);
   rgb = (rgb <= 0.003131) ? (rgb / 12.92) : pow((rgb + 0.055) / 1.055, 2.4);
   rgb = sqrt(rgb);
   [branch] if (LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5)
   {
      rgb = linear_to_gamma(VideoAutoHDR(gamma_to_linear(rgb), true, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.UIPaperWhiteNits));
   }
   o0 = float4(rgb, 1.0);
}
