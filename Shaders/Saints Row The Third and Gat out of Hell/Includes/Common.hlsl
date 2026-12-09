// Saints Row: The Third and Gat out of Hell - the game-local "Common.hlsl". Include it instead of "../Includes/Common.hlsl": it
// defines "LUMA_GAME_CB_STRUCTS" ("GameCBuffers.hlsl") before "Settings.hlsl", so "GameSettings" is this game's settings struct.

// clang-format off
// "GameCBuffers.hlsl" must come first (see above).
#include "GameCBuffers.hlsl"
#include "../../Includes/Common.hlsl"
// clang-format on

// The distortion map at the screen uv, read as the 8-bit target stored it. It's r8g8b8a8 in vanilla, FP16 once Luma upgrades it
// with the swapchain-sized targets. Each texel is clamped and re-quantized before a bilinear filter, so the writers' 0.5 neutral
// reads 128/255 again, as the readers' decode bias expects: rl_distortion_01 centres it exactly, Gat out of Hell's finals keep
// vanilla's 1 + 0.5/255 bias. The pixels sit on texel centres, so this is the texel itself.
float4 SR_LoadDistortionTexel(Texture2D<float4> map, int2 texel, int2 size)
{
   return round(saturate(map.Load(int3(clamp(texel, 0, size - 1), 0))) * 255.0) / 255.0;
}

float4 SR_SampleDistortionMap(Texture2D<float4> map, float2 uv)
{
   int2 size;
   map.GetDimensions(size.x, size.y);
   const float2 texel = uv * size - 0.5;
   const int2 base = int2(floor(texel));
   const float2 f = texel - base;
   return lerp(lerp(SR_LoadDistortionTexel(map, base, size), SR_LoadDistortionTexel(map, base + int2(1, 0), size), f.x), lerp(SR_LoadDistortionTexel(map, base + int2(0, 1), size), SR_LoadDistortionTexel(map, base + int2(1, 1), size), f.x), f.y);
}

// Linear (1.0 = paper white) -> the gamma-encoded post-process space, with the "GetUIPaperWhitePreScale" pre-scale.
float3 SR_EncodeOutput(float3 color)
{
   color *= GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, false);
   return linear_to_gamma(color, GCT_POSITIVE);
}
