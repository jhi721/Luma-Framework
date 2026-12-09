// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// Resident Evil 4 (2005) bloom add (bio4.exe blob b14881a104df, file offset 0x78c190; dgVoodoo 2.87.6 -> ps_5_0 0x06C3921A, 2.81.3 ->
// ps_4_0 0xA75FACFC, without an alpha test) and its alpha test variants ("shader_hashes_BloomAdd" in main.cpp): the frame plus half
// the blurred bright pass, full screen, no blend.
// Vanilla's, with the bloom's weight scaled by the Bloom Intensity setting.

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

Texture2D<float4> t0 : register(t0); // The frame
Texture2D<float4> t1 : register(t1); // The bloom (half resolution, fp16 in the stock game)
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

// dgVoodoo's alpha test variants (see "DgvAlphaTest"), each hash pair being 2.87.6's ps_5_0 translation and 2.81.3's ps_4_0 one
#if _9B30A652 || _EAF69DFA
#define ALPHA_TEST 2
#elif _7236EF31 || _7EE1B817
#define ALPHA_TEST 1
#else
#define ALPHA_TEST 0
#endif

void main(DGV_MAIN_SIGNATURE)
{
   const float3 bloom = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]).rgb;
   o0 = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]);
#if TONEMAP_TYPE >= 1
   o0.rgb += bloom * (0.5 * LumaSettings.GameSettings.BloomIntensity);
#else
   o0.rgb += bloom * 0.5;
   o0 = saturate(o0); // Vanilla's RGBA8 target clipped here
#endif
   DgvAlphaTest(o0.a, cb3[8].z, ALPHA_TEST);
}
