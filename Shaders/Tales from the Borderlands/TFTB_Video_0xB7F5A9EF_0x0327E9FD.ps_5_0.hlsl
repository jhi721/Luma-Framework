// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// The Bink 2 video pass (dgVoodoo 2.87.6 ps_5_0, and 2.81.3's ps_4_0 twin with the same code), with planar Y', Cr and Cb (Y' at
// v5, the half size chroma at v6). It decodes full range BT.601 Y'CbCr to R'G'B', with the 128/255 offsets folded into the bias
// (the game's own constants), and writes alpha 1.
// The only Bink files are the boot logos ("movies/"), drawn over the frame after the display map, so the output is in Luma's UI layer,
// pre-scaled for the UI paper white ("UI_DRAW_TYPE" 2). We keep the vanilla clamp (the 8 bit target clipped the decode's overshoot, the
// fp16 mirror doesn't) and add a light PumboAutoHDR.
// Adapted from the Kung Fu Panda mod's "KFP_Video".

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
   const float y = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).x;
   const float cr = ApplyDgvMask(t1.Sample(s1_s, v6.xy), cb3[46], cb3[47]).x;
   const float cb = ApplyDgvMask(t2.Sample(s2_s, v6.xy), cb3[48], cb3[49]).x;
   float3 rgb = y + cr * float3(1.402, -0.71414, 0.0) + cb * float3(0.0, -0.34414, 1.772) + float3(-0.703749, 0.531215, -0.889475);

   rgb = gamma_to_linear(saturate(rgb));
   rgb = VideoAutoHDR(rgb, LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   rgb = linear_to_gamma(rgb * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true));

   o0 = float4(rgb, 1.0);
}
