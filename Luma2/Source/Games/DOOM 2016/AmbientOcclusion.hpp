#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "Common/Math.hpp"
#include "Effects/XeGTAO/XeGTAO.hpp"
#include "ResolutionScale.hpp"

// XeGTAO and GT-VBAO in place of the game's SSDO ("directionocclusion*"), at half the scene's size: what its constant buffers tell, how strong they
// are, and what their history is of
namespace Doom {
using Luma::Math::float2;
using Luma::Math::float4;
using Luma::Math::uint2;
namespace XeGTAO = Luma::Effects::XeGTAO;

struct SsdoHighFrequency
{
   float4 render_position_to_view_texture; // Bias, 1 / size of the target
   float4 ssdo_parms; // 1, where it has faded out, depth bias, normal bias
   float4 ssdo_parms_2; // Radii: inner and outer, then the first person arms'
   float4 tex_size;
   float4 frame_number;
};

struct SsdoLowFrequency
{
   float4 projection_matrix_z;
   std::array<float4, 3> inverse_view_matrix; // Rows, w: the view's origin
   float4 resolution_scale; // Scale, 1 / scale
   std::array<float4, 2> packed_inverse_projection; // The scene's UV to view space, without the jitter
};

// "Luma_DOOM_AO.hlsl"'s constant buffer
struct AoInputs
{
   float4 projection_matrix_z;
   std::array<float4, 3> world_to_view;
   uint2 scene_size;
   float arms_depth = 0.f;
   float arms_scale = 0.f;
   float arms_limit = 0.f;
   float max_distance = 0.f;
   float2 velocity_scale; // 0: no velocity
   float4 uv_to_view;
};

static_assert(sizeof(SsdoHighFrequency) == 5 * 16 && sizeof(SsdoLowFrequency) == 7 * 16 && sizeof(AoInputs) == 7 * 16);

enum class AmbientOcclusion : int32_t
{
   Vanilla,
   XeGTAO,
   GTVBAO,
   Count,
};

// Why the game's SSDO drew, or its composite read the game's half size target
enum class AoFallback : uint8_t
{
   None,
   Constants,
   Sources,
   Target,
   Projection,
   Scale,
   Radii,
   Corner,
   Texture,
   Failed,
   Composite,
   Count,
};

inline constexpr auto AO_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "the constant buffers", "the depth, normals or smoothness", "the target", "the projection", "the resolution scale", "the radii", "a view that doesn't start at the target's corner", "a texture", "a pass failed", "the composite's binding, it reads the game's half size target"});
static_assert(AO_FALLBACK_NAMES.size() == size_t(AoFallback::Count));

struct AoTuning
{
   float radius = 1.f; // Of the game's outer one
   float arms_radius = 1.f; // The same for the first person arms
   float power = 1.f;
   float thickness = 1.f; // GT-VBAO's, of its radius
};

// Fitted to the game's medium quality with its default radii ("Source/Tools/DoomAoCheck")
constexpr AoTuning XEGTAO_TUNING = {.radius = 1.25f, .arms_radius = 1.5f, .power = 0.8f, .thickness = 0.5f};
constexpr AoTuning GTVBAO_TUNING = {.radius = 0.6f, .arms_radius = 1.5f, .power = 0.35f, .thickness = 0.35f};
constexpr XeGTAO::Quality AO_QUALITY = XeGTAO::Quality::Medium;
constexpr uint32_t AO_DENOISE_PASSES = 1;

struct AoView
{
   AoInputs inputs;
   XeGTAO::Params params; // Of half the scene's size, without the noise
};

// `size`: of the game's full size targets. `scale`: of the method's own tuning. An error says what makes no sense, the game's SSDO draws then.
inline std::expected<AoView, AoFallback> FindAoView(const SsdoHighFrequency& high, const SsdoLowFrequency& low, uint2 size, AmbientOcclusion method, const AoTuning& scale = {})
{
   const bool is_gtvbao = method == AmbientOcclusion::GTVBAO;
   const AoTuning& tuning = is_gtvbao ? GTVBAO_TUNING : XEGTAO_TUNING;
   const auto& [first, second] = low.packed_inverse_projection;
   const float4 &z_row = low.projection_matrix_z, &resolution = low.resolution_scale;
   const float near_plane = z_row.w / z_row.z;
   if (!(z_row.w < 0.f && z_row.z < -1.f && near_plane > 0.f && second.z < 0.f && first.x > 0.f && first.y < 0.f))
      return std::unexpected(AoFallback::Projection);
   if (!(resolution.x > 0.f && resolution.x <= 1.f && resolution.y > 0.f && resolution.y <= 1.f))
      return std::unexpected(AoFallback::Scale);
   if (!(high.ssdo_parms_2.y > 0.f && high.ssdo_parms_2.w > 0.f && high.ssdo_parms.y > 0.f))
      return std::unexpected(AoFallback::Radii);
   if (high.render_position_to_view_texture.x != 0.f || high.render_position_to_view_texture.y != 0.f)
      return std::unexpected(AoFallback::Corner);
   const uint2 scene_size = GetSceneSize(size, {resolution.x, resolution.y});

   constexpr float ARMS_RANGE = 0.1f; // Of the depth range
   constexpr float ARMS_THRESHOLD = 3.5f; // The game's, a view depth that isn't scaled back yet
   constexpr float ARMS_LENGTH = 512.f; // Up to it from the camera they stay in front of the near plane
   const float arms_scale = near_plane / ARMS_LENGTH;
   const float4 uv_to_view = {first.x / -second.z, first.y / -second.z, first.z / -second.z, first.w / -second.z};
   const uint2 half_size = {(scene_size.x + 1) / 2, (scene_size.y + 1) / 2};
   return AoView{
      .inputs = {.projection_matrix_z = z_row,
         .world_to_view = low.inverse_view_matrix, // Orthonormal: its rows are the columns of its inverse
         .scene_size = scene_size,
         .arms_depth = std::min(z_row.w / ARMS_THRESHOLD - z_row.z, ARMS_RANGE),
         .arms_scale = arms_scale,
         .arms_limit = near_plane * 0.9f,
         .max_distance = high.ssdo_parms.y,
         .uv_to_view = uv_to_view},
      .params = {.width = half_size.x,
         .height = half_size.y,
         // The last pixels of an odd size are half outside
         .ndc_to_view_mul = {uv_to_view.x * float(half_size.x * 2) / float(scene_size.x), uv_to_view.y * float(half_size.y * 2) / float(scene_size.y)},
         .ndc_to_view_add = {uv_to_view.z, uv_to_view.w},
         .depth_unpack = XeGTAO::DepthUnpack::Linear,
         .effect_radius = high.ssdo_parms_2.y * (tuning.radius * scale.radius),
         .radius_multiplier = 1.f,
         .final_value_power = tuning.power * scale.power,
         .gtvbao_thickness = tuning.thickness * scale.thickness,
         .near_radius_depth = near_plane,
         .near_radius = high.ssdo_parms_2.w * (tuning.arms_radius * scale.arms_radius) * arms_scale,
         .quality = AO_QUALITY,
         .mode = is_gtvbao ? XeGTAO::Mode::GTVBAO : XeGTAO::Mode::XeGTAO,
         .denoise_passes = AO_DENOISE_PASSES}};
}

// What the occlusion's history is of
struct AoFrame
{
   std::array<float4, 3> inverse_view_matrix;
   std::array<float, 2> ndc_to_view_mul; // Params'
   uint2 scene_size;
   AmbientOcclusion method = AmbientOcclusion::Vanilla;
   bool is_paused = false;
   uint64_t index = 0; // Of the present
};

// No player moves or turns so far in a frame: a teleport, a cutscene's next shot, another view
inline bool IsCut(const AoFrame& last, const AoFrame& frame)
{
   constexpr double MAX_DISTANCE = 128.0; // 3.25 m
   constexpr double MIN_COSINE = 0.7; // 45 degrees
   double distance = 0.0, cosine = 0.0;
   for (size_t i = 0; i < 3; i++)
   {
      const float4 &from = last.inverse_view_matrix[i], &to = frame.inverse_view_matrix[i];
      distance += (double(to.w) - from.w) * (double(to.w) - from.w);
      cosine += double(from.z) * to.z;
   }
   return !(distance < MAX_DISTANCE * MAX_DISTANCE && cosine > MIN_COSINE);
}

// From this frame's view space, with Core's positive depth, to the last one's. In doubles: the origins are far larger than their difference.
inline std::array<float, 12> GetViewToPrevious(const AoFrame& last, const AoFrame& frame)
{
   const auto get = [](const AoFrame& of, size_t row, size_t column) {
      const float4& values = of.inverse_view_matrix[row];
      return double(std::array{values.x, values.y, -values.z}[column]);
   };
   std::array<float, 12> result;
   for (size_t row = 0; row < 3; row++)
   {
      double offset = 0.0;
      for (size_t i = 0; i < 3; i++)
         offset += get(last, i, row) * (double(frame.inverse_view_matrix[i].w) - last.inverse_view_matrix[i].w);
      for (size_t column = 0; column < 3; column++)
         result[row * 4 + column] = float(get(last, 0, row) * get(frame, 0, column) + get(last, 1, row) * get(frame, 1, column) + get(last, 2, row) * get(frame, 2, column));
      result[row * 4 + 3] = float(offset);
   }
   return result;
}

class AoHistory
{
public:
   // Once per occlusion that is drawn. What it returns goes with GetNoiseIndex.
   XeGTAO::Temporal Advance(const AoFrame& frame)
   {
      constexpr uint64_t MAX_GAP = 2; // Presents between two frames in a row, as the game may record a frame before the last one's present
      XeGTAO::Temporal temporal = {.reset = true};
      if (last && last->scene_size == frame.scene_size && last->method == frame.method && last->is_paused == frame.is_paused && frame.index - last->index <= MAX_GAP && !IsCut(*last, frame))
         temporal = {.view_to_previous = GetViewToPrevious(*last, frame), .previous_ndc_to_view_mul = last->ndc_to_view_mul};
      last = frame;
      noise_index++;
      return temporal;
   }

   // After a frame without it
   void Drop() { last.reset(); }

   uint32_t GetNoiseIndex() const { return noise_index; }

private:
   std::optional<AoFrame> last;
   uint32_t noise_index = 0;
};

// Whether the game's target is half of its full size ones, rounded either way
constexpr bool IsHalfSize(uint2 half, uint2 size)
{
   const auto is_half = [](uint32_t a, uint32_t b) { return a == b / 2 || a == (b + 1) / 2; };
   return is_half(half.x, size.x) && is_half(half.y, size.y);
}

struct AoImage
{
   uint2 size; // 0: nothing is bound
   bool is_single_sample = true;
};

// What is wrong with what the SSDO has bound. `sources`: depth, normals and smoothness.
constexpr AoFallback CheckAoImages(const std::array<AoImage, 3>& sources, const AoImage& target, bool is_target_r8)
{
   const uint2 size = sources[0].size;
   for (const AoImage& source : sources)
   {
      if (source.size.x == 0 || source.size != size || !source.is_single_sample)
         return AoFallback::Sources;
   }
   return is_target_r8 && target.is_single_sample && IsHalfSize(target.size, size) ? AoFallback::None : AoFallback::Target;
}
} // namespace Doom
