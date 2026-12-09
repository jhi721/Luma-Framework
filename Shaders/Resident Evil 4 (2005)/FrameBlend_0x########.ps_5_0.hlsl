// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// Resident Evil 4 (2005) frame blend (bio4.exe blob 7c95a37f67e2, file offset 0x78c048; dgVoodoo 2.87.6 -> ps_5_0 0x0245FD99, 2.81.3 ->
// ps_4_0 0x6C126C46, without an alpha test) and its alpha test variants ("shader_hashes_FrameBlend" in main.cpp): lerp(frame,
// previous output, 0.35), alpha included. Its output is copied into the history, and the HUD is already in the frame, so it trails
// with the scene.
// Vanilla's, with the history's weight scaled by the Frame Blending setting.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

Texture2D<float4> t0 : register(t0); // The frame
Texture2D<float4> t1 : register(t1); // The previous output
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being 2.87.6's ps_5_0 translation and 2.81.3's ps_4_0 one
#if _5B7AFDBB || _7DABE7AF
#define ALPHA_TEST 2
#elif _264ECFA4 || _0BCF34A7
#define ALPHA_TEST 1
#else
#define ALPHA_TEST 0
#endif

void main(DGV_MAIN_SIGNATURE)
{
   const float4 history = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]);
   const float4 frame = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]);
#if TONEMAP_TYPE >= 1
   o0 = (history - frame) * (0.35 * LumaSettings.GameSettings.FrameBlending) + frame;
#else
   o0 = saturate((history - frame) * 0.35 + frame); // Vanilla's RGBA8 target clipped here
#endif
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
