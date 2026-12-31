#ifndef YOUNGBLOOD_COMMON_HLSL
#define YOUNGBLOOD_COMMON_HLSL

// clang-format off
#include "Includes/GameCBuffers.hlsl"
#include "Includes/Core/Common.hlsl"
#include "Includes/Settings.hlsl"
#include "Includes/Color/GammaCanvas.hlsl"
// clang-format on

// The canvas, from the tonemap to the final pass: the game's sRGB code values, which its 8 bit swapchain sent to displays that decode them
// as gamma 2.2. So a canvas value to the power of 2.2 is the light shown, linear BT.709, 1 = Game Paper White. Luma's goes above 1.

// The game's textures are combined with their samplers, at one binding of a descriptor set. DXC keeps them so with this on both.
#define GAME_TEXTURE(name, set, slot)                                                   \
   [[vk::combinedImageSampler]] Texture2D<float4> name : register(t##slot, space##set); \
   [[vk::combinedImageSampler]] SamplerState name##_sampler : register(s##slot, space##set);
#define SAMPLE(name, uv) name.SampleLevel(name##_sampler, uv, 0.0)
#define SAMPLE_IMPLICIT(name, uv) name.Sample(name##_sampler, uv)

// The game's reads of a render target of which only "resolutionScale" is drawn: they stop half a texel before its end
float2 ClampToScaled(float2 uv, float2 resolutionScale, float2 texelSize)
{
   return clamp(uv, 0.0, resolutionScale - texelSize / 2.0);
}

// Luma's 16 bit images of the scene: linear, with highlights far above 1, never negative, as in the game's R11G11B10_FLOAT. A NaN, 0 here, would never
// leave the bloom, the exposure and the upscalers' history.
float4 SanitizeScene(float3 color)
{
   return float4(color >= 0.0 ? min(color, 64512.0) : 0.0, 1.0); // The largest blue of the game's format
}

// The game's approximation
float FastAcos(float x)
{
   const float angle = (-0.156583 * abs(x) + PI / 2.0) * sqrt(1.0 - abs(x));
   return x >= 0.0 ? angle : PI - angle;
}

// The game's octahedral normals, in the world, without a range compression
float3 DecodeNormal(float2 encoded)
{
   float3 normal = float3(encoded, 1.0 - abs(encoded.x) - abs(encoded.y));
   if (normal.z < 0.0)
   {
      normal.xy = (1.0 - abs(encoded.yx)) * float2(encoded.x >= 0.0 ? 1.0 : -1.0, encoded.y >= 0.0 ? 1.0 : -1.0);
   }
   return normalize(normal);
}

// What takes a canvas value to the UI's, where 1 is UI Paper White
float GetSceneWhite()
{
   return linear_to_gamma1(GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true), GCT_POSITIVE);
}

// The game's weights, only used where it uses them: luminance of a linear color, luma of an encoded one
static const float3 BT709Weights = float3(0.2126, 0.7152, 0.0722);

#endif // YOUNGBLOOD_COMMON_HLSL
