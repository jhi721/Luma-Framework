#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include <vulkan/vulkan_core.h>

#include "Common/Math.hpp"

// The composite with ray traced reflections without its directional occlusion on them, only on the environment probes: "Luma_DoomEternal_ReflectionsOcclusion.hlsl"
// draws what it reads in place of three of its images
namespace DoomEternal {
using Luma::Math::float4;
using Luma::Math::uint2;

// The start of the composite's constants in set 0
struct CompositeView
{
   std::array<float4, 4> before;
   float4 occlusion_parms; // "ssdoparms". x: 0 without the occlusion.
};

// The start of those in set 1, and the shader's constant buffer
struct CompositeInstance
{
   float4 position_to_view_texture; // zw: 1 / the scene's size
};

static_assert(offsetof(CompositeView, occlusion_parms) == 64 && sizeof(CompositeView) == 80);
static_assert(offsetof(CompositeInstance, position_to_view_texture) == 0 && sizeof(CompositeInstance) == 16);

struct CompositeBinding
{
   uint32_t set = 0;
   uint32_t binding = 0;
};

// The shader's inputs, in its order
enum class OcclusionSource : uint8_t
{
   Occlusion,
   Normals,
   Mask,
   Reflections,
   Count,
};

inline constexpr std::array<CompositeBinding, size_t(OcclusionSource::Count)> OCCLUSION_SOURCES = {{{0, 6}, {0, 8}, {0, 9}, {0, 10}}}; // The composite's

// The shader's outputs, in its order, all of the scene's size
struct OcclusionOutput
{
   OcclusionSource replaced;
   VkFormat format = VK_FORMAT_UNDEFINED; // Undefined: the replaced image's own
};

inline constexpr std::array<OcclusionOutput, 3> OCCLUSION_OUTPUTS = {{
   {.replaced = OcclusionSource::Reflections, .format = VK_FORMAT_R16G16B16A16_SFLOAT},
   {.replaced = OcclusionSource::Mask}, // So the weights stay exact: the composite stops its probes at one
   {.replaced = OcclusionSource::Occlusion, .format = VK_FORMAT_R16G16B16A16_UNORM}, // The shader rounds to its steps
}};

constexpr VkFormat GetFormat(const OcclusionOutput& output, VkFormat replaced_format)
{
   return output.format == VK_FORMAT_UNDEFINED ? replaced_format : output.format;
}

// Whether the composite dims anything. If not, it keeps its own images.
constexpr bool HasOcclusion(const CompositeView& view)
{
   return view.occlusion_parms.x > 0.f;
}

// Whether the composite would read the outputs pixel by pixel. `sizes`: the sources', an x of 0 for a missing one. Only the occlusion can have another size.
inline bool CanUndoOcclusion(const CompositeInstance& instance, const std::array<uint2, size_t(OcclusionSource::Count)>& sizes)
{
   const uint2 size = sizes[size_t(OcclusionSource::Reflections)], occlusion = sizes[size_t(OcclusionSource::Occlusion)];
   if (size.x == 0 || size.y == 0 || occlusion.x == 0 || occlusion.y == 0 || sizes[size_t(OcclusionSource::Normals)] != size || sizes[size_t(OcclusionSource::Mask)] != size)
      return false;
   // At the last pixel. The samplers round to 1 / 256 of one.
   const float error_x = std::abs(instance.position_to_view_texture.z * float(size.x) - 1.f) * float(size.x);
   const float error_y = std::abs(instance.position_to_view_texture.w * float(size.y) - 1.f) * float(size.y);
   return std::max(error_x, error_y) < 1.f / 512.f;
}
} // namespace DoomEternal
