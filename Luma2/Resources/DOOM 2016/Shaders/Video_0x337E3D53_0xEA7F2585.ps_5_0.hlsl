// DOOM (2016), "binkyuv", the videos: the fullscreen ones, and in the UI and the world. The second hash is the same shader of the game's AMD set.
// The fullscreen ones, drawn onto the swapchain, also get Video AutoHDR and the UI paper white pre-scale.
#include "Includes/Video.hlsl"

cbuffer freqHigh_ubo : register(b1)
{
   float4 BinkHasAlpha : packoffset(c0); // The game's shader reads x only. y: Luma's, for a video that isn't fullscreen (Main.cpp): -1 in full range, -2 in limited range.
   float4 UIMult : packoffset(c1);
}

GAME_TEXTURE(AlphaPlane, 5)

float4 main([[vk::location(0)]] float4 tint : COLOR0, [[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   const float alpha = (BinkHasAlpha.x > 0.0 ? SAMPLE_REPEATED(AlphaPlane, uv.xy).x : 1.0) * tint.a;
   if (BinkHasAlpha.y < 0.0)
      return float4(DecodeVideo(uv.xy, BinkHasAlpha.y < -1.5) * tint.rgb * UIMult.x, alpha);
   float3 color = saturate(DecodeVideo(uv.xy) * tint.rgb * UIMult.x);

   color = gamma_to_linear(color);
   // No-op in SDR output (peak == paper white)
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   return float4(linear_to_gamma(color) * GetSceneWhite(), saturate(alpha));
}
