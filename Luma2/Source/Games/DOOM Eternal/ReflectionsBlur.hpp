#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "Common/Math.hpp"

// The blur of the ray traced reflections by the surfaces' roughness ("Luma_DoomEternal_ReflectionsBlur.hlsl"), right before the composite that reads them
namespace DoomEternal {
// The start of the composite's constants of the view (set 0, binding 0), the same in NVIDIA's and AMD's
struct TracedCompositeView
{
   Luma::Math::float4 projection_matrix_z; // Of a depth with near 0 and far 1
   std::array<Luma::Math::float4, 11> unused;
   float weapon_depth_end; // Of the same depth: what is nearer is the weapon, whose depth is squeezed by the bias
   float weapon_depth_bias;
   Luma::Math::float3 frustum_top_left; // In the world, at a view depth of 1, without the jitter
   Luma::Math::float3 frustum_x; // From the left edge to the right one
   Luma::Math::float3 frustum_y; // From the top edge to the bottom one
};

static_assert(offsetof(TracedCompositeView, weapon_depth_end) == 192 && offsetof(TracedCompositeView, weapon_depth_bias) == 196);
static_assert(offsetof(TracedCompositeView, frustum_top_left) == 200 && offsetof(TracedCompositeView, frustum_x) == 212 && offsetof(TracedCompositeView, frustum_y) == 224);
static_assert(sizeof(TracedCompositeView) == 236);

// The shader's constant buffer, of one pass
struct ReflectionsBlurConstants
{
   Luma::Math::float2 depth_projection;
   Luma::Math::float2 weapon_depth;
   Luma::Math::float3 frustum_top_left;
   float min_smoothness = 0.f;
   Luma::Math::float3 frustum_x;
   int32_t step = 1;
   Luma::Math::float3 frustum_y;
   int32_t block_size = 2;
   Luma::Math::float2 size;
   float max_variance = 0.f;
   float block_variance = 0.f;
};

static_assert(offsetof(ReflectionsBlurConstants, frustum_top_left) == 16 && offsetof(ReflectionsBlurConstants, min_smoothness) == 28 && offsetof(ReflectionsBlurConstants, frustum_x) == 32);
static_assert(offsetof(ReflectionsBlurConstants, step) == 44 && offsetof(ReflectionsBlurConstants, frustum_y) == 48 && offsetof(ReflectionsBlurConstants, block_size) == 60);
static_assert(offsetof(ReflectionsBlurConstants, size) == 64 && offsetof(ReflectionsBlurConstants, max_variance) == 72 && offsetof(ReflectionsBlurConstants, block_variance) == 76);
static_assert(sizeof(ReflectionsBlurConstants) == 5 * 16);

struct BlurBinding
{
   uint32_t set = 0;
   uint32_t binding = 0;
};

// What the passes read and write
enum class BlurImage : uint8_t
{
   // What the composite has bound, at BLUR_SOURCES
   Depth,
   Specular,
   Normals,
   GameMask,
   GameReflections,
   Occlusion, // Any size, and only to undo it
   // Luma's, of the scene's size
   Signal, // Only for blocks of more than 2 pixels: MakeBlurPasses() doesn't name it without them
   Surfaces,
   Planes,
   Reflections, // For the composite, in place of GameReflections and GameMask
   Mask,
   UndimmedOcclusion, // For the composite too, in place of Occlusion
   // Of GetSmallSize()
   SmallSignal0,
   SmallSignal1,
   SmallSurfaces,
   SmallPlanes,
   Count
};

inline constexpr std::array<BlurBinding, 6> BLUR_SOURCES = {{{0, 2}, {0, 5}, {0, 8}, {0, 9}, {0, 10}, {0, 6}}};
inline constexpr BlurBinding BLURRED_MASK = BLUR_SOURCES[size_t(BlurImage::GameMask)], BLURRED_REFLECTIONS = BLUR_SOURCES[size_t(BlurImage::GameReflections)]; // What the outputs replace

constexpr bool IsSmall(BlurImage image)
{
   return image >= BlurImage::SmallSignal0 && image < BlurImage::Count;
}

// Of Luma's
constexpr VkFormat GetFormat(BlurImage image)
{
   switch (image)
   {
   case BlurImage::Surfaces:
   case BlurImage::SmallSurfaces: return VK_FORMAT_R32G32_UINT;
   case BlurImage::Planes:
   case BlurImage::SmallPlanes: return VK_FORMAT_R8G8_UNORM;
   case BlurImage::Mask: return VK_FORMAT_R8G8_UNORM; // The game's: what isn't blurred stays the same to the last bit
   case BlurImage::UndimmedOcclusion: return VK_FORMAT_R16G16B16A16_UNORM; // As in OCCLUSION_OUTPUTS
   default: return VK_FORMAT_R16G16B16A16_SFLOAT;
   }
}

enum class BlurShader : uint8_t
{
   Prepare, // "prepare_cs"
   Shrink, // "shrink_cs"
   Blur, // "blur_cs"
   Resolve, // "resolve_cs"
   ResolveUndimmed // "resolve_undimmed_cs"
};

struct BlurPass
{
   BlurShader shader = BlurShader::Blur;
   std::vector<BlurImage> inputs; // From t0 on
   std::vector<BlurImage> outputs; // From u0 on. The groups are for the size of the first one.
   ReflectionsBlurConstants constants;
};

// The side of a block of pixels in the small images, which have about 540 lines
constexpr uint32_t GetBlockSize(uint32_t height)
{
   return std::clamp((height + 270) / 540, 2u, 8u);
}

constexpr Luma::Math::uint2 GetSmallSize(Luma::Math::uint2 size)
{
   const uint32_t block = GetBlockSize(size.y);
   return {(size.x + block - 1) / block, (size.y + block - 1) / block};
}

// The widest blur's deviation, as a part of the screen's height
inline constexpr float MAX_BLUR_DEVIATION = 0.19f;

// How much variance the steps of 1, 2, 4... pixels have together: half of each one's square
constexpr float GetStepsVariance(uint32_t steps)
{
   return (float(1u << (2 * steps)) - 1.f) / 6.f;
}

// All of them, in their order. `min_smoothness`: ssrParms.z, which the composite's constants don't have. `undims`: the last one also takes the composite's
// occlusion off the reflections. `screen_height`: which the blur is for, if the images are only a part of it, in a test. Empty for what isn't a view.
inline std::vector<BlurPass> MakeBlurPasses(const TracedCompositeView& view, float min_smoothness, Luma::Math::uint2 size, bool undims, uint32_t screen_height = 0)
{
   const auto is_axis = [](const Luma::Math::float3& axis) {
      const float square = axis.x * axis.x + axis.y * axis.y + axis.z * axis.z;
      return std::isfinite(square) && square > 0.f;
   };
   if (!is_axis(view.frustum_top_left) || !is_axis(view.frustum_x) || !is_axis(view.frustum_y) || !std::isfinite(view.projection_matrix_z.z) || !std::isfinite(view.projection_matrix_z.w) || !(min_smoothness >= 0.f && min_smoothness < 1.f) || size.x == 0 || size.y == 0)
      return {};
   using enum BlurImage;
   screen_height = screen_height == 0 ? size.y : screen_height;
   const uint32_t block = GetBlockSize(screen_height);
   const float side = float(block), deviation = MAX_BLUR_DEVIATION * float(screen_height);
   const ReflectionsBlurConstants large = {.depth_projection = {view.projection_matrix_z.z, view.projection_matrix_z.w},
      .weapon_depth = {view.weapon_depth_end, view.weapon_depth_bias},
      .frustum_top_left = view.frustum_top_left,
      .min_smoothness = min_smoothness,
      .frustum_x = view.frustum_x,
      .frustum_y = view.frustum_y,
      .block_size = int32_t(block),
      .size = {float(size.x), float(size.y)},
      .max_variance = deviation * deviation};
   ReflectionsBlurConstants shrunk = large;
   shrunk.size = {float(size.x) / side, float(size.y) / side};
   shrunk.max_variance = large.max_variance / (side * side);
   // Of the mean of a block, and of the curve that "resolve_cs" goes back with. Blocks of 2 pixels overlap, before the others there was a step of 2.
   const float mean_variance = block > 2 ? (side * side - 1.f) / 12.f + 2.f : 11.f / 12.f;
   shrunk.block_variance = mean_variance / (side * side) + 0.25f;

   std::vector<BlurPass> passes = {{BlurShader::Prepare, {Depth, Specular, Normals, GameMask, GameReflections}, {Surfaces, Planes}, large}};
   ReflectionsBlurConstants last = large;
   last.max_variance = GetStepsVariance(block > 2 ? 2 : 1);
   // Until there is a signal the shaders take the game's images at t3 and t4, which all passes have: a shader's textures need something bound. t0 isn't read.
   BlurImage signal = GameReflections;
   if (block > 2)
   {
      last.step = 2;
      passes.push_back({BlurShader::Blur, {signal, Surfaces, Planes, GameMask, GameReflections}, {Signal}, last});
      last.step = 1;
      signal = Signal;
   }
   passes.push_back({BlurShader::Shrink, {signal, Surfaces, Planes, GameMask, GameReflections}, {SmallSignal0, SmallSurfaces, SmallPlanes}, large});
   uint32_t steps = 1;
   while (GetStepsVariance(steps) + shrunk.block_variance < shrunk.max_variance)
      steps++;
   BlurImage from = SmallSignal0, to = SmallSignal1;
   for (uint32_t i = 0; i < steps; i++, std::swap(from, to))
   {
      shrunk.step = 1 << (steps - 1 - i);
      passes.push_back({BlurShader::Blur, {from, SmallSurfaces, SmallPlanes, GameMask, GameReflections}, {to}, shrunk});
   }
   passes.push_back({BlurShader::Resolve, {signal, Surfaces, Planes, GameMask, GameReflections, from, SmallSurfaces}, {Reflections, Mask}, last});
   if (undims)
   {
      BlurPass& resolve = passes.back();
      resolve.shader = BlurShader::ResolveUndimmed;
      resolve.inputs.insert(resolve.inputs.end(), {Occlusion, Normals});
      resolve.outputs.push_back(UndimmedOcclusion);
   }
   return passes;
}
} // namespace DoomEternal
