// DOOM (2016), "binkyuv", the Bink videos: planes of Y'CbCr to R'G'B'. The second hash is the same shader of the game's AMD set.
// Only for the videos drawn onto the swapchain (Main.cpp): the ones in the UI and in the world keep the game's shader.
// All of those are Bink 2, BT.601 in full range by the matrix that Bink gives with each file. Vanilla decodes every video as limited range,
// which is right for the game's few Bink 1 ones, and clips the shadows below 16 and the highlights above 235: we fix that.
// After the decode come Video AutoHDR and the UI paper white pre-scale.
#include "Includes/Common.hlsl"

cbuffer freqHigh_ubo : register(b1)
{
   float4 BinkHasAlpha : packoffset(c0);
   float4 UIMult : packoffset(c1);
}

GAME_TEXTURE(LumaPlane, 2) // Y'
GAME_TEXTURE(CrPlane, 3)
GAME_TEXTURE(CbPlane, 4)
GAME_TEXTURE(AlphaPlane, 5)

float4 main([[vk::location(0)]] float4 tint : COLOR0, [[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   const float luma = SAMPLE(LumaPlane, uv.xy).x;
   const float cr = SAMPLE(CrPlane, uv.xy).x - 128.0 / 255.0;
   const float cb = SAMPLE(CbPlane, uv.xy).x - 128.0 / 255.0;
   const float alpha = BinkHasAlpha.x > 0.0 ? SAMPLE_REPEATED(AlphaPlane, uv.xy).x : 1.0;
   float3 color = float3(luma + 1.402 * cr, luma - 0.344136 * cb - 0.714136 * cr, luma + 1.772 * cb);
   color = saturate(color * tint.rgb * UIMult.x);

   color = gamma_to_linear(color);
   // No-op in SDR output (peak == paper white)
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   return float4(linear_to_gamma(color) * GetSceneWhite(), saturate(alpha * tint.a));
}
