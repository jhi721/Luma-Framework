// The camera that DOOM Eternal's frame generation gets from the TAA's constants in two frames (TaaInputs.hpp), on made up cameras in motion and on the captured
// one: against the formula of the game's velocity fill (0xF5FCEACE), whose constants have the last frame's view, and against the two cameras themselves. Then
// which view counts as the last frame's. Also prints where the constants are, for Check.py. Built and run by Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <limits>
#include <numbers>
#include <optional>
#include <string>

#include "TaaInputs.hpp"

namespace {
using DoomEternal::FindCamera;
using DoomEternal::IsPreviousView;
using DoomEternal::KeptView;
using DoomEternal::TaaView;
using Vector = std::array<double, 3>;
using Clip = std::array<double, 4>;

// Of the game's pass that writes the camera's motion into the velocity (AMD's is 0x1FEE4474): what the motion vectors are made from
struct VelocityFillView
{
   DoomEternal::float4 projection_matrix_z;
   DoomEternal::float4 projection_matrix_y;
   DoomEternal::float4 render_view_size;
   std::array<DoomEternal::float4, 3> previous_view_projection; // Rows W, X and Y, to UV, of positions from the last frame's origin
   DoomEternal::float4 motion_blur_parms;
   float weapon_depth_end;
   float weapon_depth_bias;
   std::array<float, 3> frustum_top_left;
   std::array<float, 3> frustum_x;
   std::array<float, 3> frustum_y;
   std::array<float, 3> view_origin;
   std::array<float, 3> origin_delta;
   std::array<float, 7> rest;
};

static_assert(sizeof(VelocityFillView) == 13 * 16); // The game binds no more than that

constexpr double WIDTH = 3840.0, HEIGHT = 2160.0;
constexpr double DEGREES = std::numbers::pi / 180.0;
int failures = 0;

void Check(const std::string& name, bool passed, double error = 0.0)
{
   std::printf("%s %s%s\n", passed ? "ok  " : "FAIL", name.c_str(), error != 0.0 ? std::format(" ({:.1e})", error).c_str() : "");
   failures += !passed;
}

double Dot(const Vector& a, const Vector& b)
{
   return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

Vector Combine(double a, const Vector& x, double b, const Vector& y, double c, const Vector& z)
{
   return {a * x[0] + b * y[0] + c * z[0], a * x[1] + b * y[1] + c * z[1], a * x[2] + b * y[2] + c * z[2]};
}

// As the engine's: right handed, meters, z up
struct View
{
   Vector origin, right, up, forward;
   double tan_x = 0.0, tan_y = 0.0;

   // To the right, up and forwards
   Vector GetViewPosition(const Vector& position) const
   {
      const Vector offset = {position[0] - origin[0], position[1] - origin[1], position[2] - origin[2]};
      return {Dot(offset, right), Dot(offset, up), Dot(offset, forward)};
   }

   Vector GetPosition(double u, double v, double depth) const
   {
      const Vector offset = Combine((2.0 * u - 1.0) * tan_x * depth, right, (1.0 - 2.0 * v) * tan_y * depth, up, depth, forward);
      return {origin[0] + offset[0], origin[1] + offset[1], origin[2] + offset[2]};
   }
};

// Yaw to the left, pitch up, roll to the right, in degrees
View MakeView(const Vector& origin, double yaw, double pitch, double roll, double vertical_fov)
{
   const double sin_yaw = std::sin(yaw * DEGREES), cos_yaw = std::cos(yaw * DEGREES), sin_pitch = std::sin(pitch * DEGREES), cos_pitch = std::cos(pitch * DEGREES);
   const Vector forward = {cos_yaw * cos_pitch, sin_yaw * cos_pitch, sin_pitch}, level = {sin_yaw, -cos_yaw, 0.0}, above = {-cos_yaw * sin_pitch, -sin_yaw * sin_pitch, cos_pitch};
   const double sin_roll = std::sin(roll * DEGREES), cos_roll = std::cos(roll * DEGREES);
   const double tan_y = std::tan(vertical_fov * DEGREES / 2.0);
   return {.origin = origin, .right = Combine(cos_roll, level, -sin_roll, above, 0.0, {}), .up = Combine(sin_roll, level, cos_roll, above, 0.0, {}), .forward = forward, .tan_x = tan_y * WIDTH / HEIGHT, .tan_y = tan_y};
}

struct Planes
{
   double near_plane = 0.06;
   double far_plane = 10067.0;

   double GetStoredDepth(double depth) const // Near at 1, far at 0
   {
      return near_plane * (far_plane - depth) / (depth * (far_plane - near_plane));
   }
};

std::array<float, 3> ToFloat(const Vector& vector)
{
   return {float(vector[0]), float(vector[1]), float(vector[2])};
}

VelocityFillView MakeFill(const View& view, const View& last, const Planes& planes)
{
   VelocityFillView fill = {};
   const double range = planes.far_plane - planes.near_plane;
   fill.projection_matrix_z = {0.f, 0.f, float(-planes.far_plane / range), float(-planes.far_plane * planes.near_plane / range)};
   fill.projection_matrix_y = {0.f, float(1.0 / view.tan_y), 0.f, 0.f};
   fill.render_view_size = {float(WIDTH), float(HEIGHT), 0.f, 0.f};
   const auto get_row = [](const Vector& row) { return DoomEternal::float4{float(row[0]), float(row[1]), float(row[2]), 0.f}; };
   fill.previous_view_projection = {get_row(last.forward), get_row(Combine(0.5, last.forward, 0.5 / last.tan_x, last.right, 0.0, {})), get_row(Combine(0.5, last.forward, -0.5 / last.tan_y, last.up, 0.0, {}))};
   fill.weapon_depth_end = 0.769235f;
   fill.weapon_depth_bias = 0.2f;
   fill.frustum_top_left = ToFloat(Combine(1.0, view.forward, -view.tan_x, view.right, view.tan_y, view.up));
   fill.frustum_x = ToFloat(Combine(2.0 * view.tan_x, view.right, 0.0, {}, 0.0, {}));
   fill.frustum_y = ToFloat(Combine(-2.0 * view.tan_y, view.up, 0.0, {}, 0.0, {}));
   fill.view_origin = ToFloat(view.origin);
   fill.origin_delta = ToFloat({view.origin[0] - last.origin[0], view.origin[1] - last.origin[1], view.origin[2] - last.origin[2]});
   return fill;
}

// The TAA's of the same frame
TaaView MakeTaa(const VelocityFillView& fill)
{
   TaaView view = {.projection_matrix_z = fill.projection_matrix_z, .projection_matrix_y = fill.projection_matrix_y, .render_view_size = fill.render_view_size};
   view.weapon_depth_end = fill.weapon_depth_end;
   view.weapon_depth_bias = fill.weapon_depth_bias;
   view.frustum_top_left = fill.frustum_top_left;
   view.frustum_x = fill.frustum_x;
   view.frustum_y = fill.frustum_y;
   view.view_origin = fill.view_origin;
   view.origin_delta = fill.origin_delta;
   return view;
}

TaaView MakeTaa(const View& view, const View& last, const Planes& planes)
{
   return MakeTaa(MakeFill(view, last, planes));
}

// A camera that stood still
bool IsStill(const Luma::Camera& camera)
{
   const Luma::Camera still;
   return std::ranges::equal(camera.clip_to_prev_clip, still.clip_to_prev_clip) && std::ranges::equal(camera.prev_clip_to_clip, still.prev_clip_to_clip);
}

// The shader's own steps: where the pixel was in the last frame, in UV, and its depth there. `depth`: near at 0.
std::array<double, 3> RunFill(const VelocityFillView& fill, double u, double v, double depth)
{
   const double view_depth = fill.projection_matrix_z.w / (std::clamp(depth, 0.0, 1.0) + fill.projection_matrix_z.z);
   Vector position;
   for (size_t i = 0; i < 3; i++)
      position[i] = fill.origin_delta[i] + (double(fill.frustum_top_left[i]) + double(fill.frustum_x[i]) * u + double(fill.frustum_y[i]) * v) * view_depth;
   const auto project = [&position](const DoomEternal::float4& row) { return Dot(position, {row.x, row.y, row.z}) + row.w; };
   const auto& [w, x, y] = fill.previous_view_projection;
   return {project(x) / project(w), project(y) / project(w), project(w)};
}

Clip Transform(const Clip& vector, const float (&matrix)[16])
{
   Clip result = {};
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
         result[column] += vector[row] * matrix[row * 4 + column];
   }
   return result;
}

// In pixels
double GetDistance(const Clip& clip, double u, double v)
{
   return std::hypot(((clip[0] / clip[3] + 1.0) / 2.0 - u) * WIDTH, ((1.0 - clip[1] / clip[3]) / 2.0 - v) * HEIGHT);
}

struct Errors
{
   double fill = 0.0, truth = 0.0, depth = 0.0, back = 0.0, view = 0.0, projection = 0.0;
   double motion = 0.0; // The longest
   int points = 0;
};

// Over the image and over the depth. Points that were next to the last camera's plane or behind it have no place in its image.
Errors Compare(const View& view, const View& last, const Planes& planes, const Luma::Camera& camera, const VelocityFillView& fill)
{
   Errors errors;
   // In floats, from which the matrix got it
   const double depth_a = 1.0 + fill.projection_matrix_z.z, depth_b = -double(fill.projection_matrix_z.w);
   for (const double depth : {0.1, 0.5, 2.0, 10.0, 70.0, 900.0, 9000.0})
   {
      if (depth < planes.near_plane)
         continue;
      for (int i = 0; i < 81; i++)
      {
         const double u = (i % 9 + 0.5) / 9.0, v = (i / 9 + 0.5) / 9.0;
         const double stored = planes.GetStoredDepth(depth);
         const Clip clip = {2.0 * u - 1.0, 1.0 - 2.0 * v, stored, 1.0};
         const Vector position = view.GetPosition(u, v, depth);
         const Vector expected = view.GetViewPosition(position);
         const Clip in_view = Transform({position[0], position[1], position[2], 1.0}, camera.world_to_view);
         for (size_t axis = 0; axis < 3; axis++)
            errors.view = std::max(errors.view, std::abs(in_view[axis] - expected[axis]) / (depth + std::hypot(view.origin[0], view.origin[1], view.origin[2])));
         const Clip projected = Transform({expected[0], expected[1], expected[2], 1.0}, camera.view_to_clip);
         errors.projection = std::max({errors.projection, GetDistance(projected, u, v), std::abs(projected[2] / projected[3] - stored) / stored * (depth < 1000.0), std::abs(projected[3] / depth - 1.0)});

         const Vector before = last.GetViewPosition(position);
         if (before[2] < 0.3 * depth)
            continue;
         errors.points++;
         const double last_u = (before[0] / before[2] / last.tan_x + 1.0) / 2.0, last_v = (1.0 - before[1] / before[2] / last.tan_y) / 2.0;
         const Clip moved = Transform(clip, camera.clip_to_prev_clip);
         // The fill takes the depth back from what is stored, as the matrix does
         const std::array<double, 3> filled = RunFill(fill, u, v, 1.0 - stored);
         errors.fill = std::max(errors.fill, GetDistance(moved, filled[0], filled[1]));
         errors.truth = std::max(errors.truth, GetDistance(moved, last_u, last_v));
         errors.depth = std::max({errors.depth, std::abs(moved[2] / moved[3] - (depth_a + depth_b / filled[2])), std::abs(moved[3] * depth / before[2] - 1.0) * (depth < 1000.0)});
         errors.motion = std::max(errors.motion, std::hypot((last_u - u) * WIDTH, (last_v - v) * HEIGHT));
         const Clip back = Transform(moved, camera.prev_clip_to_clip);
         errors.back = std::max({errors.back, GetDistance(back, u, v), std::abs(back[2] / back[3] - stored)});
      }
   }
   return errors;
}

void CheckMotion()
{
   struct Case
   {
      const char* name;
      View view, last;
      Planes planes;
   };

   const Vector here = {-32.6, 481.9, 120.8};
   const Case cases[] = {
      {"a still camera", MakeView(here, 20.0, -5.0, 0.0, 77.5), MakeView(here, 20.0, -5.0, 0.0, 77.5)},
      {"a turn to the left", MakeView(here, 23.0, -5.0, 0.0, 77.5), MakeView(here, 20.0, -5.0, 0.0, 77.5)},
      {"a look up", MakeView(here, 20.0, -2.0, 0.0, 77.5), MakeView(here, 20.0, -5.0, 0.0, 77.5)},
      {"a roll", MakeView(here, 20.0, -5.0, 4.0, 77.5), MakeView(here, 20.0, -5.0, 0.0, 77.5)},
      {"a step", MakeView({-32.45, 481.8, 120.85}, 20.0, -5.0, 0.0, 77.5), MakeView(here, 20.0, -5.0, 0.0, 77.5)},
      {"a zoom", MakeView(here, 20.0, -5.0, 0.0, 36.0), MakeView(here, 20.0, -5.0, 0.0, 40.0)},
      {"all of it in a rolled view", MakeView({-32.45, 481.8, 120.85}, 203.0, 52.0, 33.0, 60.0), MakeView(here, 200.0, 50.0, 30.0, 63.0)},
      {"all of it straight down", MakeView({-32.45, 481.8, 120.85}, -87.0, -89.0, -2.0, 103.0), MakeView(here, -90.0, -87.0, 0.0, 100.0)},
      {"all of it 1 km away", MakeView({1000.15, -2000.1, 1000.05}, 23.0, 2.0, 1.0, 77.5), MakeView({1000.0, -2000.0, 1000.0}, 20.0, 1.0, 0.0, 80.0)},
      {"all of it 100 km away", MakeView({1e5 + 0.125, -1e5 + 0.25, 1000.05}, 23.0, 2.0, 1.0, 77.5), MakeView({1e5, -1e5, 1000.0}, 20.0, 1.0, 0.0, 80.0)},
      {"other planes", MakeView({-32.45, 481.8, 120.85}, 23.0, 2.0, 1.0, 77.5), MakeView(here, 20.0, 1.0, 0.0, 80.0), {.near_plane = 0.5, .far_plane = 9500.0}},
   };

   struct Aspect
   {
      const char* text;
      double limit;
   };

   constexpr std::array ASPECTS = {
      Aspect{"the matrix is the fill's formula, in pixels", 0.01},
      Aspect{"and where the last camera had it, in pixels", 0.01},
      Aspect{"with its depth there", 1e-5},
      Aspect{"the other way back to this frame", 0.01},
      Aspect{"the view has x to the right, y up and z forwards, in meters", 3e-7},
      Aspect{"the projection is the image's, with the stored depth", 0.01},
      Aspect{"the planes", 0.01}, // The far one is what is left of a float next to 1
      Aspect{"the vertical field of view", 1e-6},
   };

   struct Worst
   {
      double error = 0.0;
      const char* name = "none";
   };

   std::array<Worst, ASPECTS.size()> worst;
   bool has_points = true;
   for (const auto& [name, view, last, planes] : cases)
   {
      const VelocityFillView fill = MakeFill(view, last, planes);
      const TaaView last_view = MakeTaa(last, last, {}); // Its planes don't count
      const auto camera = FindCamera(MakeTaa(fill), &last_view);
      has_points &= camera && camera->has_matrices;
      if (!camera)
         continue;
      const Errors errors = Compare(view, last, planes, *camera, fill);
      std::printf("     %s: vectors of up to %.0f pixels, %d points\n", name, errors.motion, errors.points);
      has_points &= errors.points > 300;
      const std::array<double, ASPECTS.size()> found = {errors.fill, errors.truth, errors.depth, errors.back, errors.view, errors.projection,
         std::max(std::abs(camera->near_plane / planes.near_plane - 1.0), std::abs(camera->far_plane / planes.far_plane - 1.0)), std::abs(camera->vert_fov - 2.0 * std::atan(view.tan_y))};
      for (size_t i = 0; i < found.size(); i++)
      {
         if (!(found[i] <= worst[i].error)) // True for NaN
            worst[i] = {found[i], name};
      }
   }
   Check("made up cameras: each case has a camera and enough points", has_points);
   for (size_t i = 0; i < ASPECTS.size(); i++)
      Check(std::string("made up cameras: ") + ASPECTS[i].text + ", worst in " + worst[i].name, worst[i].error < ASPECTS[i].limit, worst[i].error);
   const View view = MakeView(here, 20.0, -5.0, 0.0, 77.5);
   TaaView endless = MakeTaa(view, view, {});
   endless.projection_matrix_z.z = -1.f;
   const auto camera = FindCamera(endless, &endless);
   Check("an endless projection has finite planes", camera && std::abs(camera->near_plane - 0.06f) < 1e-4f && std::isfinite(camera->far_plane) && camera->far_plane > 1000.f);
}

template <typename Target, size_t Count>
Target FromWords(const std::array<uint32_t, Count>& words)
{
   static_assert(sizeof(words) == sizeof(Target));
   return std::bit_cast<Target>(words);
}

// Of the same place in the game: the fill's constants (0xF5FCEACE, frame 97267) and the TAA's (0x83AC5FCA, frame 84263)
const VelocityFillView CAPTURED_FILL = FromWords<VelocityFillView>(std::array<uint32_t, 52>{
   0x00000000, 0x00000000, 0xBF800032, 0xBD75C2EF, 0x00000000, 0x3F9F560C, 0x00000000, 0x00000000, 0x44F00000, 0x44870000, 0x00000000, 0x00000000, 0x3E03B6FD, 0xBF7D8942, 0xBD514C53, 0x00000000, 0xBE90D4DC, 0xBF0A4FC7,
   0xBCD14C53, 0x00000000, 0x3D76A6CA, 0xBEED6362, 0xBF25AB26, 0x00000000, 0x40000000, 0x40000000, 0x39ED4639, 0x3BF3ADFA, 0x3F44EC9C, 0x3E4CCCCD, 0x3FC66BE4, 0xBF58DE5C, 0x3F404DB3, 0xC03547C6, 0xBEBC5AB0, 0x00000000,
   0xBC2D3E00, 0x3DA6BC60, 0xBFCD6278, 0xC20268C3, 0x43F0FD9E, 0x42F1B6FA, 0x00000000, 0x00000000, 0x00000000, 0x42000000, 0x00000008, 0x42000000, 0x42000000, 0x42000000, 0x401C65A9, 0x00000000});
const TaaView CAPTURED_TAA = FromWords<TaaView>(std::array<uint32_t, 56>{
   0x00000000, 0x00000000, 0xBF800032, 0xBD75C2EF, 0x00000000, 0x3F9F560C, 0x00000000, 0x00000000, 0x45700000, 0x45070000, 0x00000000, 0x00000000, 0xBD88B680, 0x3E184D32, 0xBC3F9CAE, 0x3AA01730, 0x3F7EDEC6, 0xBD319CD0,
   0x00000000, 0xBCC261DD, 0x00000000, 0x00000000, 0x3F7AC826, 0x3D9A803F, 0x40000000, 0x40000000, 0x39B7CDD5, 0x3BF3ADFA, 0x3F44EC9C, 0x3E4CCCCD, 0x3FC66BE4, 0xBF58DE5C, 0x3F404DB3, 0xC03547C6, 0xBEBC5AB0, 0x00000000,
   0xBC2D3E00, 0x3DA6BC60, 0xBFCD6278, 0xC20268C3, 0x43F0FD9E, 0x42F1B6FA, 0x00000000, 0x00000000, 0x00000000, 0x42000000, 0x00000008, 0x42000000, 0x42000000, 0x42000000, 0x3DCCCCCD, 0x3FA00000, 0x3D4CCCCD, 0x3CF5C28F,
   0x4B371B00, 0x3E03B6FD});

void CheckCaptured()
{
   const auto camera = FindCamera(CAPTURED_TAA, &CAPTURED_TAA);
   Check("captured: there is a camera", camera.has_value());
   if (!camera)
      return;
   Check("captured: 77.552 degrees, 0.06 m, 10067 m", std::abs(camera->vert_fov / DEGREES - 77.552) < 1e-3 && std::abs(camera->near_plane - 0.06) < 1e-5 && std::abs(camera->far_plane - 10067.0) < 5.0, camera->far_plane);
   // Towards -y, a little to +x and down, with the right side at -x
   const float* const view = camera->world_to_view;
   const double view_error = std::max({std::abs(view[0] + 0.991671), std::abs(view[1] - 0.006581), std::abs(view[2] - 0.128628), std::abs(view[6] + 0.990376), std::abs(view[9] - 0.998695), std::abs(view[10] + 0.051098)});
   Check("captured: the view's axes", view_error < 1e-4, view_error);
   double error = 0.0, fill_error = 0.0, origin_error = 0.0;
   const Clip origin = Transform({CAPTURED_TAA.view_origin[0], CAPTURED_TAA.view_origin[1], CAPTURED_TAA.view_origin[2], 1.0}, camera->world_to_view);
   for (size_t axis = 0; axis < 3; axis++)
      origin_error = std::max(origin_error, std::abs(origin[axis]));
   Check("captured: the view's origin", origin_error < 1e-4, origin_error);
   for (const double depth : {0.1, 1.0, 10.0, 1000.0})
   {
      const double stored = (1.0 + CAPTURED_FILL.projection_matrix_z.z) - CAPTURED_FILL.projection_matrix_z.w / depth;
      for (const double u : {0.01, 0.5, 0.99})
      {
         for (const double v : {0.01, 0.5, 0.99})
         {
            const Clip moved = Transform({2.0 * u - 1.0, 1.0 - 2.0 * v, stored, 1.0}, camera->clip_to_prev_clip);
            const std::array<double, 3> filled = RunFill(CAPTURED_FILL, u, v, 1.0 - stored);
            error = std::max(error, GetDistance(moved, u, v));
            fill_error = std::max(fill_error, GetDistance(moved, filled[0], filled[1]));
         }
      }
   }
   Check("captured: the camera stands still, in pixels", error < 0.01, error);
   Check("captured: with the game's own rows of the last frame too, in pixels", fill_error < 0.01, fill_error);
}

void CheckPreviousView()
{
   const auto keep = [](uint64_t frame, std::optional<uint32_t> phase, const View& view, const View& last) { return KeptView{.frame = frame, .phase = phase, .view = MakeTaa(view, last, {})}; };
   const View first = MakeView({-32.6, 481.9, 120.8}, 20.0, -5.0, 0.0, 77.5), second = MakeView({-32.45, 481.8, 120.85}, 23.0, -5.0, 0.0, 77.5), third = MakeView({-32.3, 481.7, 120.9}, 26.0, -5.0, 0.0, 77.5);
   const KeptView last = keep(100, 4, first, first);
   Check("the last view: the one of the frame before", IsPreviousView(last, keep(101, 5, second, first)));
   Check("the last view: none before the first frame", !IsPreviousView({}, keep(1, 5, first, first)) && !IsPreviousView({}, keep(1, std::nullopt, {}, {})));
   Check("the last view: with up to 2 presents in between, as frames and presents can overlap, not after a gap",
      IsPreviousView(last, keep(100, 5, second, first)) && IsPreviousView(last, keep(102, 5, second, first)) && !IsPreviousView(last, keep(103, 5, second, first)) && !IsPreviousView(last, keep(5000, 5, second, first)));
   Check("the last view: not after a teleport, which has no motion or another one", !IsPreviousView(last, keep(101, 5, MakeView({500.0, 20.0, 3.0}, 20.0, -5.0, 0.0, 77.5), MakeView({500.0, 20.0, 3.0}, 20.0, -5.0, 0.0, 77.5))) && !IsPreviousView(last, keep(101, 5, MakeView({500.0, 20.0, 3.0}, 20.0, -5.0, 0.0, 77.5), MakeView({499.9, 20.0, 3.0}, 20.0, -5.0, 0.0, 77.5))));
   Check("the last view: the motion is from it, not to it", !IsPreviousView(keep(100, 4, second, second), keep(101, 5, first, MakeView({-32.75, 482.0, 120.75}, 0.0, 0.0, 0.0, 77.5))));
   bool axes = true;
   for (size_t axis = 0; axis < 3; axis++)
   {
      Vector moved = first.origin;
      moved[axis] += 0.01;
      axes &= !IsPreviousView(last, keep(101, 5, MakeView(moved, 20.0, -5.0, 0.0, 77.5), MakeView(moved, 20.0, -5.0, 0.0, 77.5)));
   }
   Check("the last view: a centimeter on any axis tells", axes);
   Check("the last view: not one before a skipped frame, by the origin without a phase", !IsPreviousView(last, keep(102, 6, third, second)) && !IsPreviousView(last, keep(102, std::nullopt, third, second)));
   const View turned = MakeView(first.origin, 23.0, -5.0, 0.0, 77.5), turned_on = MakeView(first.origin, 26.0, -5.0, 0.0, 77.5);
   Check("the last view: not one before a skipped frame that only turned, by the phase", !IsPreviousView(last, keep(102, 6, turned_on, turned)) && !IsPreviousView(last, keep(101, 4, turned, first)));
   Check("the last view: without a phase such a frame can't be told", IsPreviousView(last, keep(102, std::nullopt, turned_on, turned)));
   Check("the last view: the phase starts over after 32", IsPreviousView(keep(100, 31, first, first), keep(101, 0, second, first)) && !IsPreviousView(keep(100, 31, first, first), keep(101, 1, second, first)));
   KeptView broken = keep(101, 5, second, first);
   broken.view.view_origin[2] = broken.view.origin_delta[2] = std::numeric_limits<float>::quiet_NaN();
   Check("the last view: not with NaN", !IsPreviousView(last, broken));

   // The engine's floats, from origins that it can have in more precision than it gives
   bool rounds = true;
   for (const double distance : {0.0, 0.5, 480.0, 9000.0, 1e5})
   {
      for (int i = 0; i < 200; i++)
      {
         const View from = MakeView({distance + i * 0.0137, -distance - i * 0.0071, distance / 3.0 + i * 0.0009}, 0.0, 0.0, 0.0, 77.5);
         const View to = MakeView({from.origin[0] + i * 0.0031, from.origin[1] - 0.17, from.origin[2] + 1e-5 * i}, 0.0, 0.0, 0.0, 77.5);
         rounds &= IsPreviousView(keep(100, 4, from, from), keep(101, 5, to, from));
      }
   }
   Check("the last view: whatever the floats round, up to 100 km away", rounds);
}

void CheckRefused()
{
   const View view = MakeView({-32.45, 481.8, 120.85}, 23.0, 2.0, 1.0, 77.5), last = MakeView({-32.6, 481.9, 120.8}, 20.0, 1.0, 0.0, 77.5);
   const TaaView good = MakeTaa(view, last, {}), good_last = MakeTaa(last, last, {});
   const auto good_camera = FindCamera(good, &good_last), first_camera = FindCamera(good, nullptr);
   Check("without a last view: the same view and projection, and a camera that stood still",
      good_camera && first_camera && !IsStill(*good_camera) && IsStill(*first_camera) && first_camera->has_matrices && std::ranges::equal(good_camera->world_to_view, first_camera->world_to_view) && std::ranges::equal(good_camera->view_to_clip, first_camera->view_to_clip));
   const auto change = [](TaaView changed, const auto& function) {
      function(changed);
      return changed;
   };
   const auto is_refused = [&](const auto& function) { return !FindCamera(change(good, function), &good_last); };
   const auto is_last_refused = [&](const auto& function) {
      const TaaView changed = change(good_last, function);
      const auto camera = FindCamera(good, &changed);
      return camera && camera->has_matrices && IsStill(*camera);
   };
   Check("refused: empty constants", !FindCamera(TaaView{}, &good_last));
   Check("a broken last view is none: empty constants", is_last_refused([](TaaView& of) { of = {}; }));
   const auto check_frustum = [](const auto& is_broken) {
      return is_broken([](TaaView& of) { of.frustum_x = {}; }) && is_broken([](TaaView& of) { of.frustum_y = {}; }) && is_broken([](TaaView& of) { of.frustum_top_left = {}; }) && is_broken([](TaaView& of) { of.frustum_x = of.frustum_y; }) &&
         is_broken([](TaaView& of) { of.projection_matrix_y.y *= 1.1f; }) && is_broken([](TaaView& of) {
            for (std::array<float, 3>* const axis : {&of.frustum_top_left, &of.frustum_x, &of.frustum_y})
               std::ranges::transform(*axis, axis->begin(), [](float value) { return value * 2.f; });
            of.projection_matrix_y.y /= 2.f;
         });
   };
   Check("refused: a frustum without an axis, a skewed one, one of another field of view and one at another depth", check_frustum(is_refused));
   Check("a broken last view is none: the same", check_frustum(is_last_refused));
   bool depths = true;
   for (const auto& [z, w] : {std::array{0.f, 0.f}, {-1.00001f, 0.f}, {-1.00001f, 0.06f}, {1.00001f, -0.06f}, {-0.9f, -0.06f}, {0.f, -0.06f}})
      depths &= is_refused([z, w](TaaView& of) { of.projection_matrix_z = {0.f, 0.f, z, w}; });
   Check("refused: a depth without a near plane or with a far one that isn't behind it", depths);
   bool finite = true, last_finite = true, motion = true;
   for (size_t at = 0; at < offsetof(TaaView, rest) / sizeof(float); at++)
   {
      const bool is_frustum = at == 5 || (at >= 30 && at < 39), is_motion = at >= 42;
      const bool is_read = at == 2 || at == 3 || is_frustum || (at >= 39 && at < 42);
      for (const float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()})
      {
         const auto write = [at, value](TaaView& of) { std::memcpy(reinterpret_cast<std::byte*>(&of) + at * sizeof(float), &value, sizeof(float)); };
         finite &= is_refused(write) == is_read;
         last_finite &= is_last_refused(write) == is_frustum;
         if (is_motion)
         {
            const auto camera = FindCamera(change(good, write), &good_last);
            motion &= camera && IsStill(*camera);
         }
      }
   }
   Check("refused: NaN and infinity in any value that the view is made of", finite);
   Check("a broken last view is none: NaN and infinity in its frustum", last_finite);
   Check("an endless motion is none", motion);
}

// For Check.py, which has them from the SPIR-V
template <typename View>
void PrintOffsets(const char* name)
{
   const auto print = [name](const char* field, size_t offset) { std::printf("offset %s %s %zu\n", name, field, offset); };
   print("projectionmatrixz", offsetof(View, projection_matrix_z));
   print("projectionmatrixy", offsetof(View, projection_matrix_y));
   print("customviewprojectiondepthrangendc", offsetof(View, weapon_depth_end));
   print("customviewprojectiondepthbias", offsetof(View, weapon_depth_bias));
   print("frustumvectl_x", offsetof(View, frustum_top_left));
   print("frustumvecdirx_x", offsetof(View, frustum_x));
   print("frustumvecdiry_x", offsetof(View, frustum_y));
   print("globalvieworigin_x", offsetof(View, view_origin));
   print("globalvieworigindeltatoprev_x", offsetof(View, origin_delta));
   print("size", sizeof(View));
}
} // namespace

int main()
{
   PrintOffsets<TaaView>("taa");
   PrintOffsets<VelocityFillView>("fill");
   for (size_t i = 0; i < 3; i++)
      std::printf("offset fill prevcenteredworldtowindow%c %zu\n", "wxy"[i], offsetof(VelocityFillView, previous_view_projection) + i * sizeof(DoomEternal::float4));
   CheckMotion();
   CheckCaptured();
   CheckPreviousView();
   CheckRefused();
   return failures;
}
