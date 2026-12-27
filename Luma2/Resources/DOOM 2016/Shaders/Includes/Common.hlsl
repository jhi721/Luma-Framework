#ifndef DOOM_2016_COMMON_HLSL
#define DOOM_2016_COMMON_HLSL

// clang-format off
#include "Includes/GameCBuffers.hlsl"
#include "Includes/Core/Common.hlsl"
#include "Includes/Settings.hlsl"
#include "Includes/Color/GammaCanvas.hlsl"
// clang-format on

// The canvas, from the tonemap to the final pass: the game's sRGB code values, which its 8 bit swapchain sent to displays that decode them
// as gamma 2.2. So a canvas value to the power of 2.2 is the light shown, linear BT.709, 1 = Game Paper White. Luma's goes above 1.

// LUMA_PASS 1: the pass is drawn by Luma, with its own bindings: the game's textures at the slots of its pixel shader and one sampler
#if LUMA_PASS
SamplerState LinearSampler : register(s0); // Clamps
#define GAME_TEXTURE(name, slot) Texture2D<float4> name : register(t##slot);
#define SAMPLE_LEVEL(name, uv, level) name.SampleLevel(LinearSampler, uv, level)
#else
// The game's textures are combined with their samplers, at one binding. DXC keeps them so with this on both.
#define GAME_TEXTURE(name, slot)                                            \
   [[vk::combinedImageSampler]] Texture2D<float4> name : register(t##slot); \
   [[vk::combinedImageSampler]] SamplerState name##_sampler : register(s##slot);
#define SAMPLE_LEVEL(name, uv, level) name.SampleLevel(name##_sampler, uv, level)
#define SAMPLE_IMPLICIT(name, uv) name.Sample(name##_sampler, uv)
#endif
// For a pass the game has as a pixel and as a compute shader, with other bindings
#if COMPUTE && !LUMA_PASS
#define PASS_TEXTURE(name, pixel_slot, compute_slot) GAME_TEXTURE(name, compute_slot)
#else
#define PASS_TEXTURE(name, pixel_slot, compute_slot) GAME_TEXTURE(name, pixel_slot)
#endif
#define SAMPLE(name, uv) SAMPLE_LEVEL(name, uv, 0.0)

// A texture whose sampler repeats it, which Luma's doesn't: bilinear by hand
float4 SampleRepeated(Texture2D<float4> map, float2 uv)
{
   uint2 size;
   map.GetDimensions(size.x, size.y);
   const float2 position = uv * float2(size) - 0.5;
   const float2 base = floor(position);
   const float2 weight = position - base;
   const uint2 texel0 = uint2(int2(base) + int2(size)) % size; // Above -1 "uv" is right, and anything stays in the texture
   const uint2 texel1 = (texel0 + 1u) % size;
   const float4 top = lerp(map.Load(int3(texel0, 0)), map.Load(int3(texel1.x, texel0.y, 0)), weight.x);
   const float4 bottom = lerp(map.Load(int3(texel0.x, texel1.y, 0)), map.Load(int3(texel1, 0)), weight.x);
   return lerp(top, bottom, weight.y);
}
#if LUMA_PASS
#define SAMPLE_REPEATED(name, uv) SampleRepeated(name, uv)
#else
#define SAMPLE_REPEATED(name, uv) SAMPLE(name, uv)
#endif

// The game's reads of a render target of which only "resolutionScale" is drawn: they stop half a texel before its end
float2 ClampToScaled(float2 uv, float2 resolutionScale, float2 texelSize)
{
   return clamp(uv, 0.0, resolutionScale - texelSize / 2.0);
}

// The 11 and 10 bit floats of the game's targets have 6 and 5 bits of mantissa: 2 to 7% of luminance a step, more than the vanilla dither
// covers above 0.5. "threshold" (0 to 1, 0.5 on average) moves a value by up to half of its step.
float3 DitherCanvas(float3 canvas, float threshold)
{
   const float3 steps = exp2(floor(log2(max(canvas, 1e-4))) - float3(6.0, 6.0, 5.0));
   return max(0.0, canvas + (threshold - 0.5) * steps);
}

// What takes a canvas value to the UI's, where 1 is UI Paper White
float GetSceneWhite()
{
   return linear_to_gamma1(GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true), GCT_POSITIVE);
}

// The game's weights, only used where it uses them: luminance of a linear color, luma of an encoded one
static const float3 BT709Weights = float3(0.2126, 0.7152, 0.0722);

#endif // DOOM_2016_COMMON_HLSL
