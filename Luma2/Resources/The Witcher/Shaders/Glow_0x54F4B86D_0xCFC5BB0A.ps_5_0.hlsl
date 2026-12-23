// The Witcher EE glow composite ("glow_fx.bfx" ps_1_1; dgVoodoo 2.87.x ps_5_0 0x54F4B86D, 2.81.3 ps_4_0 0xCFC5BB0A, with the
// same registers), the last pass of the Lua "ColorGlow" effect:
// backbuffer = glow_intensity * blurred bright pass (t0, quarter size) + scene copy "full" (t1).
// Transcribed from the translated disassembly. dgVoodoo ends every ps_1_x with "mov_sat o0", the [0, 1] output range of ps_1_x.
// The 8-bit canvas clamped anyway but the upgraded fp16 canvas doesn't, so we leave the color unclamped to keep the scene's
// highlights above 1. Alpha keeps the clamp.
// With Luma Bloom on, Core's pyramid (t6, built at the brightpass, see Main.cpp) replaces the game's blurred bright pass. It's added
// the vanilla way, on the encoded values.

// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings before the shared Settings.hlsl, keep FIRST
#include "Includes/Compat/DgVoodoo.hlsl" // DGV_MAIN_SIGNATURE
// clang-format on

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants, c<N> at cb4[N] for pixel shaders. c0 is the area's glow intensity.
}

Texture2D<float4> t0 : register(t0); // blurred bright pass
Texture2D<float4> t1 : register(t1); // scene copy
Texture2D<float4> t6 : register(t6); // Luma bloom, the pyramid's output level (1/8 res, Main.cpp "LUMA_BLOOM_SLOT"), encoded; null with Luma Bloom off

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);

// Full dgVoodoo interpolator set; v5 = TEXCOORD0 and v6 = TEXCOORD1 carry the two UVs
void main(DGV_MAIN_SIGNATURE)
{
   const float4 glow = t0.Sample(s0_s, v5.xy);
   const float4 scene = t1.Sample(s1_s, v6.xy);
   float3 glow_rgb = glow.rgb;
   [branch] if (LumaSettings.GameSettings.LumaBloomEnable > 0.5)
   {
      glow_rgb = LumaSettings.GameSettings.BloomIntensity * t6.Sample(s0_s, v6.xy).rgb;
   }
   o0 = float4(cb4[0].rgb * glow_rgb + scene.rgb, saturate(cb4[0].w * glow.w + scene.w));
}
