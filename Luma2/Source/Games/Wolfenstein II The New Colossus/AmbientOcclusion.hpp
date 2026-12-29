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

// XeGTAO and GT-VBAO in place of the game's SSDO ("computedirectionalocclusion2d"), at half the scene's size: what its constant buffer tells, how
// strong they are, and what their history is of. The game's units are meters.
namespace Wolfenstein2 {
using Luma::Math::float2;
using Luma::Math::float4;
using Luma::Math::uint2;
namespace XeGTAO = Luma::Effects::XeGTAO;

// The SSDO's "_viewUniforms_ubo"
struct SsdoConstants
{
   float4 projection_matrix_z;
   float4 ssdo_parms_2; // y: normal bias, z: where it has faded out
   std::array<float4, 3> inverse_view_matrix; // Rows, w: the view's origin
   float4 resolution_scale; // Scale, 1 / scale
   std::array<float4, 2> packed_inverse_projection; // The scene's UV to view space
   float4 frame_number;
};

// "Luma_Wolfenstein2_AO.hlsl"'s constant buffer
struct AoInputs
{
   float4 projection_matrix_z;
   std::array<float4, 3> world_to_view;
   uint2 scene_size;
   float2 velocity_scale; // 0: no velocity
   float4 uv_to_view;
   float max_distance = 0.f;
   std::array<float, 3> padding = {};
};

static_assert(sizeof(SsdoConstants) == 9 * 16 && sizeof(AoInputs) == 7 * 16);

enum class AmbientOcclusion : int32_t
{
   Vanilla,
   XeGTAO,
   GTVBAO,
   Count,
};

// Why the game's SSDO drew
enum class AoFallback : uint8_t
{
   None,
   Constants,
   Sources,
   Projection,
   Scale,
   Distance,
   Shaders,
   Failed, // For AO_RETRY_FRAMES: the SSDO is left out before Luma's is drawn, so a frame that fails has the last occlusion of the game's
   Count,
};

inline constexpr auto AO_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "the constant buffer", "the normals or smoothness", "the projection", "the resolution scale", "the distance", "Luma's shaders, which aren't compiled yet", "a pass that didn't run (its shader may still be compiling)"});
static_assert(AO_FALLBACK_NAMES.size() == size_t(AoFallback::Count));

struct AoTuning
{
   float radius = 1.f; // Meters
   float power = 1.f;
   float thickness = 1.f; // GT-VBAO's, of its radius
};

// Fitted to the game's high quality on a captured frame, to the powers of 2 and 4 that the composite takes it to
constexpr AoTuning XEGTAO_TUNING = {.radius = 1.2f, .power = 1.15f, .thickness = 0.5f};
constexpr AoTuning GTVBAO_TUNING = {.radius = 1.2f, .power = 0.8f, .thickness = 0.35f};
constexpr XeGTAO::Quality AO_QUALITY = XeGTAO::Quality::Medium;
constexpr uint32_t AO_DENOISE_PASSES = 1;
constexpr uint64_t AO_RETRY_FRAMES = 60;
constexpr uint64_t MAX_FRAME_GAP = 2; // Presents between two frames in a row, as the game may record a frame before the last one's present
// The game's SMAA and FXAA leave the shimmer of fine normal maps (grates, treadplates) as it is: at 1 the history there restarts all the time
constexpr float AO_HISTORY_DEVIATIONS = 2.f;

struct AoView
{
   AoInputs inputs;
   XeGTAO::Params params; // Of half the scene's size, without the noise
};

// `size`: of the game's full size targets. `scale`: of the method's own tuning. An error says what makes no sense, the game's SSDO draws then.
inline std::expected<AoView, AoFallback> FindAoView(const SsdoConstants& constants, uint2 size, AmbientOcclusion method, const AoTuning& scale = {})
{
   const bool is_gtvbao = method == AmbientOcclusion::GTVBAO;
   const AoTuning& tuning = is_gtvbao ? GTVBAO_TUNING : XEGTAO_TUNING;
   const auto& [first, second] = constants.packed_inverse_projection;
   const float4 &z_row = constants.projection_matrix_z, &resolution = constants.resolution_scale;
   if (!(z_row.w < 0.f && z_row.z < -1.f && second.z < 0.f && first.x > 0.f && first.y < 0.f))
      return std::unexpected(AoFallback::Projection);
   if (!(resolution.x > 0.f && resolution.x <= 1.f && resolution.y > 0.f && resolution.y <= 1.f))
      return std::unexpected(AoFallback::Scale);
   if (!(constants.ssdo_parms_2.z > 0.f))
      return std::unexpected(AoFallback::Distance);
   const uint2 scene_size = GetSceneSize(size, {resolution.x, resolution.y});
   const float4 uv_to_view = {first.x / -second.z, first.y / -second.z, first.z / -second.z, first.w / -second.z};
   const uint2 half_size = {(scene_size.x + 1) / 2, (scene_size.y + 1) / 2};
   constexpr uint32_t MIN_SIZE = 16; // Core's
   if (half_size.x < MIN_SIZE || half_size.y < MIN_SIZE)
      return std::unexpected(AoFallback::Scale);
   return AoView{
      .inputs = {.projection_matrix_z = z_row,
         .world_to_view = constants.inverse_view_matrix, // Orthonormal: its rows are the columns of its inverse
         .scene_size = scene_size,
         .uv_to_view = uv_to_view,
         .max_distance = constants.ssdo_parms_2.z},
      .params = {.width = half_size.x,
         .height = half_size.y,
         // The last pixels of an odd size are half outside
         .ndc_to_view_mul = {uv_to_view.x * float(half_size.x * 2) / float(scene_size.x), uv_to_view.y * float(half_size.y * 2) / float(scene_size.y)},
         .ndc_to_view_add = {uv_to_view.z, uv_to_view.w},
         .depth_unpack = XeGTAO::DepthUnpack::Linear,
         .effect_radius = tuning.radius * scale.radius,
         .radius_multiplier = 1.f,
         .final_value_power = tuning.power * scale.power,
         .gtvbao_thickness = tuning.thickness * scale.thickness,
         .quality = AO_QUALITY,
         .mode = is_gtvbao ? XeGTAO::Mode::GTVBAO : XeGTAO::Mode::XeGTAO,
         .denoise_passes = AO_DENOISE_PASSES}};
}

// What the occlusion's history is of
struct AoFrame
{
   std::array<float4, 3> inverse_view_matrix;
   std::array<float, 2> ndc_to_view_mul; // Params'
   uint2 size; // Params', which an adaptive scale changes
   AmbientOcclusion method = AmbientOcclusion::Vanilla;
   uint64_t index = 0; // Of the present
};

// No player moves or turns so far in a frame: a teleport, a cutscene's next shot, another view
inline bool IsCut(const AoFrame& last, const AoFrame& frame)
{
   constexpr double MAX_DISTANCE = 3.25; // Meters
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
      XeGTAO::Temporal temporal = {.reset = true};
      if (last && last->method == frame.method && frame.index - last->index <= MAX_FRAME_GAP && !IsCut(*last, frame))
         temporal = {.view_to_previous = GetViewToPrevious(*last, frame), .previous_ndc_to_view_mul = last->ndc_to_view_mul, .previous_size = {last->size.x, last->size.y}};
      temporal.history_deviations = AO_HISTORY_DEVIATIONS;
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
} // namespace Wolfenstein2
