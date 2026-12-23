#pragma once

#include <cmath>
#include <cstddef>
#include <optional>

#include "DeviceData/DeviceData.hpp"

namespace Luma {
// The camera of a game that only has the product of its view and projection (unjittered, 16 values): row-major for row vectors
// (clip = p * M), or for column vectors (clip = M * p) without `row_vectors`. The view and projection it splits into, for row vectors
// and in meters like the planes, are the game's up to the handedness: the view's z axis points forwards. The projection must be
// centered (an off center one's terms stay in the axes). None if it isn't a perspective (a menu's zeroed matrix).
// `clip_to_prev_clip` is left to the game.
template <typename T>
std::optional<Camera> MakeViewProjectionCamera(const T* matrix, bool row_vectors, double meters_per_unit, bool inverted_depth = false)
{
   const auto at = [&](size_t row, size_t column) { return double(row_vectors ? matrix[row * 4 + column] : matrix[column * 4 + row]); };
   const auto length = [&](size_t column) { return std::hypot(at(0, column), at(1, column), at(2, column)); };
   const double x_scale = length(0);
   const double y_scale = length(1);
   const double w_scale = length(3); // 1, unless the game scales its clip space
   if (!(x_scale > 0.0) || !(y_scale > 0.0) || !(w_scale > 0.0))
      return std::nullopt;
   const double depth_scale = (at(0, 2) * at(0, 3) + at(1, 2) * at(1, 3) + at(2, 2) * at(2, 3)) / w_scale;
   // Device depth = a + b / view depth
   const double a = depth_scale / w_scale;
   const double b = (at(3, 2) - a * at(3, 3)) / w_scale;
   double near_plane = 0.0;
   double far_plane = 0.0;
   if (inverted_depth)
   {
      near_plane = b / (1.0 - a);
      far_plane = a < -1e-6 ? -b / a : near_plane * 1e6;
   }
   else
   {
      near_plane = -b / a;
      far_plane = a > 1.0 + 1e-6 ? b / (1.0 - a) : near_plane * 1e6;
   }
   Camera camera;
   camera.vert_fov = float(2.0 * std::atan(1.0 / y_scale));
   camera.near_plane = float(near_plane * meters_per_unit);
   camera.far_plane = float(far_plane * meters_per_unit);
   if (!(camera.near_plane > 0.f) || !(camera.far_plane > 0.f) || !std::isfinite(camera.near_plane) || !std::isfinite(camera.far_plane) || !std::isfinite(camera.vert_fov))
      return std::nullopt;
   camera.has_matrices = true;
   for (size_t row = 0; row < 4; row++)
   {
      const double scale = row == 3 ? meters_per_unit : 1.0;
      camera.world_to_view[row * 4 + 0] = float(at(row, 0) / x_scale * scale);
      camera.world_to_view[row * 4 + 1] = float(at(row, 1) / y_scale * scale);
      camera.world_to_view[row * 4 + 2] = float(at(row, 3) / w_scale * scale);
      camera.world_to_view[row * 4 + 3] = row == 3 ? 1.f : 0.f;
   }
   camera.view_to_clip[0] = float(x_scale);
   camera.view_to_clip[5] = float(y_scale);
   camera.view_to_clip[10] = float(depth_scale);
   camera.view_to_clip[11] = float(w_scale);
   camera.view_to_clip[14] = float(b * w_scale * meters_per_unit);
   camera.view_to_clip[15] = 0.f;
   return camera;
}
} // namespace Luma
