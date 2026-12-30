// Wolfenstein II's camera for frame generation (FindCamera in TaaInputs.hpp), on made up cameras: its matrices against the motion vectors that
// "Luma_Wolfenstein2_SRInputs.hlsl" makes from the same constants. Built and run by Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>

#include "TaaInputs.hpp"

namespace {
using Wolfenstein2::float2;
using Wolfenstein2::float4;
using Vector = std::array<double, 3>;
using Point = std::array<double, 4>;

constexpr float2 TARGET_SIZE = {3840.f, 2160.f};
constexpr double RADIANS = 3.14159265358979 / 180.0;
constexpr float DEPTH_Z = -1.00002f, DEPTH_W = -0.06f; // The game's

int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

double Dot(const Vector& a, const Vector& b)
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

Point Transform(const Point& point, const float* matrix)
{
   Point result = {};
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
      {
         result[column] += point[row] * matrix[row * 4 + column];
      }
   }
   return result;
}

// Z is up, as in the game
struct View
{
   Vector origin = {};
   double yaw = 0.0, pitch = 0.0, roll = 0.0; // Degrees
   double vertical_fov = 60.0;

   // Right, up, forward
   std::array<Vector, 3> GetAxes() const
   {
      const double cy = std::cos(yaw * RADIANS), sy = std::sin(yaw * RADIANS), cp = std::cos(pitch * RADIANS), sp = std::sin(pitch * RADIANS), cr = std::cos(roll * RADIANS), sr = std::sin(roll * RADIANS);
      const Vector right = {sy, -cy, 0.0}, up = {-cy * sp, -sy * sp, cp};
      std::array<Vector, 3> axes = {{{}, {}, {cy * cp, sy * cp, sp}}};
      for (size_t i = 0; i < 3; i++)
      {
         axes[0][i] = right[i] * cr + up[i] * sr;
         axes[1][i] = up[i] * cr - right[i] * sr;
      }
      return axes;
   }

   // Half the size of the view at a depth of 1
   std::array<double, 2> GetExtent() const
   {
      const double y = std::tan(vertical_fov * RADIANS / 2.0);
      return {y * TARGET_SIZE.x / TARGET_SIZE.y, y};
   }
};

Wolfenstein2::TaaInputs GetInputs(const View& current, const View& last, float resolution_scale = 1.f, double length = 1.0)
{
   Wolfenstein2::TaaInputs inputs = {};
   Wolfenstein2::TaaView& view = inputs.view;
   const auto [right, up, forward] = current.GetAxes();
   const auto extent = current.GetExtent();
   const auto get_corner = [&](double x, double y) {
      const auto get = [&](size_t i) { return float(forward[i] + right[i] * x * extent[0] + up[i] * y * extent[1]); };
      return float4{get(0), get(1), get(2), 9.f};
   };
   view.projection_matrix_z = {0.f, 0.f, DEPTH_Z, DEPTH_W};
   view.frustum_top_left = get_corner(-1.0, 1.0);
   view.frustum_top_right = get_corner(1.0, 1.0);
   view.frustum_bottom_left = get_corner(-1.0, -1.0);
   view.frustum_bottom_right = get_corner(1.0, -1.0);
   view.resolution_scale = {resolution_scale, resolution_scale, 1.f / resolution_scale, 1.f / resolution_scale};
   view.view_origin = {float(current.origin[0]), float(current.origin[1]), float(current.origin[2]), 1.f};

   // W = the depth, U = (1 + x) / 2, V = (1 - y) / 2, both times W
   const auto [last_right, last_up, last_forward] = last.GetAxes();
   const auto last_extent = last.GetExtent();
   const std::array<Vector, 3> steps = {{{}, last_right, last_up}};
   const std::array<double, 3> scales = {0.0, 0.5 / last_extent[0], -0.5 / last_extent[1]};
   for (size_t i = 0; i < 3; i++)
   {
      Vector row;
      for (size_t j = 0; j < 3; j++)
      {
         row[j] = (last_forward[j] * (i == 0 ? 1.0 : 0.5) + steps[i][j] * scales[i]) * length;
      }
      view.previous_view_projection[i] = {float(row[0]), float(row[1]), float(row[2]), float(-Dot(row, last.origin))};
   }
   inputs.instance.tex_size = {TARGET_SIZE.x, TARGET_SIZE.y, 1.f / TARGET_SIZE.x, 1.f / TARGET_SIZE.y};
   inputs.previous_origin = Wolfenstein2::GetPreviousOrigin(view);
   return inputs;
}

// The shader's GetRay
std::array<float, 3> GetRay(const Wolfenstein2::TaaView& view, float2 uv)
{
   const float2 position = {uv.x * view.resolution_scale.z, uv.y * view.resolution_scale.w};
   const auto get = [&](float float4::* axis) {
      const float top = std::lerp(view.frustum_top_left.*axis, view.frustum_top_right.*axis, position.x);
      const float bottom = std::lerp(view.frustum_bottom_left.*axis, view.frustum_bottom_right.*axis, position.x);
      return std::lerp(bottom, top, 1.f - position.y);
   };
   return {get(&float4::x), get(&float4::y), get(&float4::z)};
}

// The shader's GetMotionVector, for what doesn't move on its own. None behind the previous camera.
std::optional<float2> GetMotionVector(const Wolfenstein2::TaaInputs& inputs, float2 uv, float depth)
{
   const Wolfenstein2::TaaView& view = inputs.view;
   const float view_depth = view.projection_matrix_z.w / (depth + view.projection_matrix_z.z);
   const std::array<float, 3> ray = GetRay(view, uv);
   const auto project = [&](size_t i, float origin) {
      const float4& row = view.previous_view_projection[i];
      return origin + (ray[0] * view_depth * row.x + ray[1] * view_depth * row.y + ray[2] * view_depth * row.z);
   };
   const float w = project(0, inputs.previous_origin.x), x = project(1, inputs.previous_origin.y), y = project(2, inputs.previous_origin.z);
   if (!(w > 0.f))
      return std::nullopt;
   return float2{-(uv.x - x * (1.f / w) * view.resolution_scale.x) * inputs.instance.tex_size.x, -(uv.y - y * (1.f / w) * view.resolution_scale.y) * inputs.instance.tex_size.y};
}

struct Errors
{
   double pixels = 0.0; // Of the motion
   double depth = 0.0; // Of the previous device depth
   double back = 0.0; // Pixels, to the previous clip space and back
   double inverse = 0.0; // The largest of the two matrices' product from the identity's
   double view = 0.0; // Meters
   double projection = 0.0; // Clip space over its w
   double motion = 0.0; // The largest, in pixels
   int points = 0;
};

std::optional<Errors> Measure(const View& current, const View& last, float resolution_scale, double length)
{
   const Wolfenstein2::TaaInputs inputs = GetInputs(current, last, resolution_scale, length);
   const std::optional<Luma::Camera> camera = Wolfenstein2::FindCamera(inputs);
   if (!camera || !camera->has_matrices)
      return std::nullopt;
   Errors errors;
   for (size_t row = 0; row < 4; row++)
   {
      Point step;
      std::copy_n(&camera->clip_to_prev_clip[row * 4], 4, step.begin());
      const Point product = Transform(step, camera->prev_clip_to_clip);
      for (size_t column = 0; column < 4; column++)
      {
         errors.inverse = std::max(errors.inverse, std::abs(product[column] - (row == column ? 1.0 : 0.0)));
      }
   }
   const double width = double(TARGET_SIZE.x) * resolution_scale, height = double(TARGET_SIZE.y) * resolution_scale; // The scene's
   const std::array<Vector, 3> axes = current.GetAxes(), last_axes = last.GetAxes();
   const auto extent = current.GetExtent();
   for (int row = 0; row < 9; row++)
   {
      for (int column = 0; column < 16; column++)
      {
         for (const double meters : {0.3, 1.0, 5.0, 30.0, 200.0, 1000.0, 0.0}) // 0: the sky
         {
            const float2 uv = {(std::floor(float(width) * (column + 0.5f) / 16.f) + 0.5f) / TARGET_SIZE.x, (std::floor(float(height) * (row + 0.5f) / 9.f) + 0.5f) / TARGET_SIZE.y};
            const float depth = (meters > 0.0 ? float(DEPTH_W / meters - DEPTH_Z) : 1.f);
            const std::optional<float2> motion = GetMotionVector(inputs, uv, depth);
            if (!motion)
               continue;
            errors.points++;
            errors.motion = std::max(errors.motion, double(std::hypot(motion->x, motion->y)));
            const Point clip = {uv.x / resolution_scale * 2.0 - 1.0, 1.0 - uv.y / resolution_scale * 2.0, depth, 1.0};
            const Point previous = Transform(clip, camera->clip_to_prev_clip);
            const double x = (previous[0] / previous[3] - clip[0]) / 2.0 * width, y = (clip[1] - previous[1] / previous[3]) / 2.0 * height;
            errors.pixels = std::max({errors.pixels, std::abs(x - motion->x), std::abs(y - motion->y)});
            const Point back = Transform(previous, camera->prev_clip_to_clip);
            errors.back = std::max({errors.back, std::abs(back[0] / back[3] - clip[0]) / 2.0 * width, std::abs(back[1] / back[3] - clip[1]) / 2.0 * height});

            // The same point without the constants
            const double view_depth = double(DEPTH_W) / (double(depth) + DEPTH_Z);
            const Point position = {clip[0] * extent[0] * view_depth, clip[1] * extent[1] * view_depth, view_depth, 1.0};
            Point world = {0.0, 0.0, 0.0, 1.0};
            for (size_t i = 0; i < 3; i++)
            {
               world[i] = current.origin[i] + axes[0][i] * position[0] + axes[1][i] * position[1] + axes[2][i] * position[2];
            }
            const double last_depth = Dot(last_axes[2], {world[0] - last.origin[0], world[1] - last.origin[1], world[2] - last.origin[2]});
            errors.depth = std::max(errors.depth, std::abs(previous[2] / previous[3] - (DEPTH_W / last_depth - DEPTH_Z)));
            const Point seen = Transform(world, camera->world_to_view), drawn = Transform(position, camera->view_to_clip);
            for (size_t i = 0; i < 3; i++)
            {
               errors.view = std::max(errors.view, std::abs(seen[i] - position[i]));
               errors.projection = std::max(errors.projection, std::abs(drawn[i] / drawn[3] - clip[i]));
            }
         }
      }
   }
   return errors;
}

void CheckCameras()
{
   struct Case
   {
      const char* name;
      View current, last;
      double smallest_motion; // That the largest one must have, in pixels
   };

   const View view = {.origin = {12.5, -7.25, 1.75}, .yaw = 40.0, .pitch = -12.0, .roll = 3.0};
   const View far_view = {.origin = {-6144.5, 4096.25, 812.75}, .yaw = 205.0, .pitch = 9.0};
   const View scope = {.origin = {310.0, 95.5, -20.0}, .yaw = -75.0, .pitch = 4.0, .vertical_fov = 8.0};
   const auto from = [](View last, Vector moved, double yaw, double pitch, double roll, double fov) {
      for (size_t i = 0; i < 3; i++)
      {
         last.origin[i] -= moved[i];
      }
      last.yaw -= yaw;
      last.pitch -= pitch;
      last.roll -= roll;
      last.vertical_fov -= fov;
      return last;
   };
   const std::array<Case, 7> cases = {{
      {"still", view, view, 0.0},
      {"turning", view, from(view, {}, 4.0, -1.5, 1.0, 0.0), 100.0},
      {"moving", view, from(view, {0.125, 0.0625, -0.03125}, 0.0, 0.0, 0.0, 0.0), 100.0},
      {"turning and moving", view, from(view, {-0.09375, 0.125, 0.03125}, -3.0, 2.0, 0.5, 0.0), 100.0},
      {"turning and moving far from the world's origin", far_view, from(far_view, {0.125, -0.0625, 0.03125}, 2.0, 1.0, 0.0, 0.0), 100.0},
      {"a scope", scope, from(scope, {0.015625, 0.03125, 0.0}, 0.25, -0.125, 0.0, 0.0), 100.0},
      {"a scope that zooms in", scope, from(scope, {}, 0.125, 0.0, 0.0, -2.0), 100.0},
   }};
   for (const Case& test : cases)
   {
      bool passed = true;
      for (const float resolution_scale : {1.f, 0.5f})
      {
         for (const double length : {1.0, 2.0}) // The game only divides by W: its scale can be any
         {
            const std::optional<Errors> errors = Measure(test.current, test.last, resolution_scale, length);
            const bool good = errors && errors->points > 900 && errors->motion >= test.smallest_motion * resolution_scale && errors->pixels < 0.01 && errors->back < 0.01 && errors->inverse < 1e-4 && errors->depth < 1e-4 && errors->view < 2e-3 && errors->projection < 1e-5;
            passed &= good;
            if (errors && (!good || (resolution_scale == 1.f && length == 1.0)))
            {
               std::printf("     %d points, motion up to %.1f px, off by %.5f px, back %.5f px, inverse %.1e, depth %.1e, view %.1e m, projection %.1e\n", errors->points, errors->motion, errors->pixels, errors->back, errors->inverse, errors->depth, errors->view, errors->projection);
            }
         }
      }
      char name[128];
      std::snprintf(name, sizeof(name), "%s: the shader's motion, and the view, at 100 and 50%%", test.name);
      Check(name, passed);
   }
   const std::optional<Luma::Camera> camera = Wolfenstein2::FindCamera(GetInputs(view, view));
   const std::optional<Wolfenstein2::Projection> projection = Wolfenstein2::FindProjection(GetInputs(view, view).view);
   const auto is_near = [](float a, float b) { return std::abs(a - b) <= std::abs(b) * 1e-3f; };
   Check("the field of view and the planes are FindProjection's", camera && projection && is_near(camera->vert_fov, projection->vertical_fov) && is_near(camera->near_plane, projection->near_plane) && is_near(camera->far_plane, projection->far_plane));
   Check("60 degrees, near 0.06 m, far 3000 m", camera && is_near(camera->vert_fov, float(60.0 * RADIANS)) && is_near(camera->near_plane, 0.06f) && std::abs(camera->far_plane - 3000.f) < 15.f);
}

void CheckBroken()
{
   const View current = {.origin = {12.5, -7.25, 1.75}, .yaw = 40.0, .pitch = -12.0}, last = {.origin = {12.25, -7.25, 1.75}, .yaw = 42.0, .pitch = -12.0};
   const Wolfenstein2::TaaInputs valid = GetInputs(current, last);
   Check("none from empty constants", !Wolfenstein2::FindCamera({}));

   Wolfenstein2::TaaInputs inputs = valid;
   Wolfenstein2::TaaView& view = inputs.view;
   const std::array<float*, 26> read = {&view.projection_matrix_z.z, &view.projection_matrix_z.w,
      &view.frustum_top_left.x, &view.frustum_top_left.y, &view.frustum_top_left.z, &view.frustum_top_right.x, &view.frustum_top_right.y, &view.frustum_top_right.z,
      &view.frustum_bottom_left.x, &view.frustum_bottom_left.y, &view.frustum_bottom_left.z, &view.frustum_bottom_right.x, &view.frustum_bottom_right.y, &view.frustum_bottom_right.z,
      &view.view_origin.x, &view.view_origin.y, &view.view_origin.z,
      &view.previous_view_projection[0].x, &view.previous_view_projection[0].y, &view.previous_view_projection[0].z, &view.previous_view_projection[1].x, &view.previous_view_projection[2].x,
      &inputs.previous_origin.x, &inputs.previous_origin.y, &inputs.previous_origin.z, &view.previous_view_projection[2].z};
   bool refused = Wolfenstein2::FindCamera(inputs).has_value();
   for (float* const value : read)
   {
      const float before = *value;
      for (const float broken : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()})
      {
         *value = broken;
         refused &= !Wolfenstein2::FindCamera(inputs);
      }
      *value = before;
   }
   Check("none from a NaN or an infinity in any of the constants it reads", refused);

   const auto is_refused = [&valid](auto&& change) {
      Wolfenstein2::TaaInputs changed = valid;
      change(changed.view);
      return !Wolfenstein2::FindCamera(changed);
   };
   Check("none without the projection", is_refused([](auto& v) { v.projection_matrix_z = {}; }));
   Check("none without the view's corners", is_refused([](auto& v) { v.frustum_top_left = v.frustum_top_right = v.frustum_bottom_left = v.frustum_bottom_right = {}; }));
   bool rows = is_refused([](auto& v) { v.previous_view_projection = {}; });
   for (size_t i = 0; i < 3; i++)
   {
      Wolfenstein2::TaaInputs changed = valid;
      changed.view.previous_view_projection[i] = {};
      changed.previous_origin = Wolfenstein2::GetPreviousOrigin(changed.view);
      const bool row = !Wolfenstein2::FindCamera(changed);
      if (!row)
         std::printf("     a camera without the previous row %zu\n", i);
      rows &= row;
   }
   Check("none without the previous frame's rows, nor without one of them", rows);
}
} // namespace

int main()
{
   CheckCameras();
   CheckBroken();
   return failures;
}
