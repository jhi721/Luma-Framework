// Hashes registered from C++ ("redirected_shader_hashes"): originally 0x2E7A77CA.
// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// Kung Fu Panda: the Bink video pass with planar Y'/Cr/Cb (Game.exe VA 0x94D6B8 ps_2_0; dgVoodoo 2.87.6 -> ps_5_0 0x2E7A77CA, 2.81.3 ->
// ps_4_0 0xCE4B3CFA), BT.601 limited range Y'CbCr -> R'G'B' (the translation's folded constants are "YUVtoRGB" type 3's), alpha 1
// (it overwrites through SRC_ALPHA blending). Then the vanilla clamp (the 8 bit frame clipped the limited range undershoot, the fp16 mirror doesn't), a light
// PumboAutoHDR and the UI_DRAW_TYPE 2 pre-scale. Adapted from the Dead Space Trilogy mod's DS3_VideoYCbCr.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

Texture2D<float4> t0 : register(t0); // Y'
Texture2D<float4> t1 : register(t1); // Cr
Texture2D<float4> t2 : register(t2); // Cb
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

void main(DGV_MAIN_SIGNATURE)
{
   const float3 ycrcb = float3(ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).x, ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]).x,
                               ApplyDgvMask(t2.Sample(s2_s, v5.xy), cb3[48], cb3[49]).x);
   float3 rgb = YUVtoRGB(ycrcb.x, ycrcb.y, ycrcb.z, 3);

   rgb = saturate(rgb);
   rgb = gamma_to_linear(rgb);
   rgb = VideoAutoHDR(rgb, LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   // LumaData.CustomData3 != 0: drawn over the display mapped frame, in Luma's UI layer. Else an in-world screen the display map later
   // maps with the scene.
   rgb = linear_to_gamma(rgb * (LumaData.CustomData3 != 0 ? GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true) : 1.0));

   o0 = float4(rgb, 1.0);
}
