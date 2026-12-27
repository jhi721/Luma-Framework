// The part of DOOM (2016)'s super resolution that reads the TAA's constant buffers (TaaInputs.hpp), on values captured in the game, and the
// game's pause (PauseState.hpp), on made up memory and, given its path, in the game's executable. Built and run by Check.py. Exit code: the
// failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#include "PauseState.hpp"
#include "TaaInputs.hpp"

namespace {
int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

using Kernel = std::array<float, 9>;

// "filterweights3" to "filterweights5" of 8 frames in a row, from the first phase on
constexpr std::array<Kernel, 8> KERNELS = {{
   {0.037107147f, 0.12138834f, 0.06711464f, 0.09026038f, 0.2952681f, 0.16325136f, 0.037107147f, 0.12138834f, 0.06711464f},
   {0.041167565f, 0.0744586f, 0.022761222f, 0.15617603f, 0.28247118f, 0.08634848f, 0.10013702f, 0.18111497f, 0.05536496f},
   {0.03420255f, 0.16609289f, 0.13632153f, 0.053343102f, 0.25904232f, 0.21261024f, 0.014061093f, 0.06828283f, 0.056043454f},
   {0.02139705f, 0.057449542f, 0.026069956f, 0.101373166f, 0.27217972f, 0.12351209f, 0.08117326f, 0.21794452f, 0.09890075f},
   {0.09752997f, 0.14478086f, 0.03632495f, 0.18996242f, 0.2819946f, 0.07075137f, 0.06253431f, 0.09283066f, 0.023290854f},
   {0.023290854f, 0.09283066f, 0.06253431f, 0.07075137f, 0.2819946f, 0.18996242f, 0.03632495f, 0.14478086f, 0.09752997f},
   {0.09890077f, 0.21794452f, 0.08117326f, 0.123512074f, 0.27217972f, 0.101373166f, 0.026069956f, 0.057449542f, 0.02139705f},
   {0.03670845f, 0.044725224f, 0.009210007f, 0.19435252f, 0.23679726f, 0.04876229f, 0.17391427f, 0.21189553f, 0.043634422f},
}};

// How far the game's projection moves the image in the same phases, read from a first person draw's matrices: (0.5 - Halton 3, Halton 2 - 0.5)
constexpr std::array<Doom::float2, 8> JITTERS = {{
   {1.f / 6.f, 0.f},
   {-1.f / 6.f, -0.25f},
   {7.f / 18.f, 0.25f},
   {1.f / 18.f, -0.375f},
   {-5.f / 18.f, 0.125f},
   {5.f / 18.f, -0.125f},
   {-1.f / 18.f, 0.375f},
   {-7.f / 18.f, -0.4375f},
}};

Doom::TaaHighFrequency GetConstants(const Kernel& k)
{
   Doom::TaaHighFrequency constants = {};
   constants.filter_weights_3_4 = {{{k[0], k[1], k[2], k[3]}, {k[4], k[5], k[6], k[7]}}};
   constants.filter_weights_5.x = k[8];
   return constants;
}

// A camera turned around all axes, at 16:9
Doom::TaaLowFrequency GetView(float vertical_fov)
{
   const float y = std::tan(vertical_fov / 2.f), x = y * 16.f / 9.f;
   const auto turn = [](Doom::float4 v) {
      const float a = 0.7f, b = -1.1f;
      v = {v.x * std::cos(a) - v.y * std::sin(a), v.x * std::sin(a) + v.y * std::cos(a), v.z, v.w};
      return Doom::float4{v.x, v.y * std::cos(b) - v.z * std::sin(b), v.y * std::sin(b) + v.z * std::cos(b), v.w};
   };
   return {.projection_matrix_z = {0.f, 0.f, -1.00004172f, -3.00012517f},
      .frustum_top_left = turn({-x, y, 1.f, 9.f}),
      .frustum_top_right = turn({x, y, 1.f, 9.f}),
      .frustum_bottom_left = turn({-x, -y, 1.f, 9.f}),
      .frustum_bottom_right = turn({x, -y, 1.f, 9.f})};
}

bool IsNear(float a, float b, float tolerance)
{
   return std::abs(a - b) <= tolerance;
}

using Point = std::array<double, 4>;

Point Transform(const Point& point, const float* matrix)
{
   Point result = {};
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
         result[column] += point[row] * matrix[row * 4 + column];
   }
   return result;
}

// The previous frame's rows for a view, from its corners
void SetPrevious(Doom::TaaInputs* inputs, const Doom::TaaLowFrequency& view, float length)
{
   const auto &tl = view.frustum_top_left, &tr = view.frustum_top_right, &bl = view.frustum_bottom_left, &br = view.frustum_bottom_right;
   const auto get_row = [&](float a, float b, float c, float d, float center) {
      const auto get = [&](float Doom::float4::* axis) { return (a * (tl.*axis) + b * (tr.*axis) + c * (bl.*axis) + d * (br.*axis)) / 4.f; };
      const Doom::float4 step = {get(&Doom::float4::x), get(&Doom::float4::y), get(&Doom::float4::z)};
      const float squared = step.x * step.x + step.y * step.y + step.z * step.z;
      return Doom::float4{step.x / squared * center, step.y / squared * center, step.z / squared * center};
   };
   const Doom::float4 w = get_row(1.f, 1.f, 1.f, 1.f, 1.f), x = get_row(-1.f, 1.f, -1.f, 1.f, 0.5f), y = get_row(-1.f, -1.f, 1.f, 1.f, 0.5f);
   std::array<Doom::float4, 3> rows = {w, {x.x + w.x / 2.f, x.y + w.y / 2.f, x.z + w.z / 2.f}, {y.x + w.x / 2.f, y.y + w.y / 2.f, y.z + w.z / 2.f}};
   for (Doom::float4& row : rows)
   {
      row = {row.x * length, row.y * length, row.z * length};
      row.w = -(row.x * view.view_origin.x + row.y * view.view_origin.y + row.z * view.view_origin.z);
   }
   inputs->high.previous_view_projection = rows;
   inputs->previous_origin = Doom::GetPreviousOrigin(inputs->high, inputs->low);
}

void CheckCamera()
{
   constexpr double METERS = 0.0254;
   constexpr float FOV = 1.35f;
   Doom::TaaInputs inputs = {.low = GetView(FOV)};
   inputs.low.view_origin = {1604.f, 104.f, 443.f, 1.f};
   Doom::TaaLowFrequency last = GetView(FOV * 0.9f);
   last.view_origin = {1601.f, 106.f, 442.f, 1.f};
   for (const float length : {1.f, 2.f}) // The game only divides by W, so its scale can be any
   {
      SetPrevious(&inputs, last, length);
      const auto camera = Doom::FindCamera(inputs, METERS);
      Check("a camera with matrices", camera && camera->has_matrices);
      if (!camera)
         return;
      double error = 0.0, back_error = 0.0, view_error = 0.0, largest = 0.0;
      for (const double x : {-0.9, 0.1, 0.8})
      {
         for (const double y : {-0.7, 0.2, 0.9})
         {
            for (const double depth : {4.0, 50.0, 3000.0})
            {
               const auto& low = inputs.low;
               const Point clip = {x * depth, y * depth, double(low.projection_matrix_z.w) - low.projection_matrix_z.z * depth, depth};
               const Point previous = Transform(clip, camera->clip_to_prev_clip);
               // As the shader's GetMotionVector
               const auto get = [&](float Doom::float4::* axis) {
                  const double right = (x + 1.0) / 2.0, down = (1.0 - y) / 2.0;
                  const double top = (low.frustum_top_left.*axis) * (1.0 - right) + (low.frustum_top_right.*axis) * right;
                  const double bottom = (low.frustum_bottom_left.*axis) * (1.0 - right) + (low.frustum_bottom_right.*axis) * right;
                  return (top * (1.0 - down) + bottom * down) * depth;
               };
               const std::array<double, 3> offset = {get(&Doom::float4::x), get(&Doom::float4::y), get(&Doom::float4::z)};
               const auto project = [&](size_t i, double origin) {
                  const Doom::float4& row = inputs.high.previous_view_projection[i];
                  return offset[0] * row.x + offset[1] * row.y + offset[2] * row.z + origin;
               };
               const double w = project(0, inputs.previous_origin.x), u = project(1, inputs.previous_origin.y) / w, v = project(2, inputs.previous_origin.z) / w;
               error = std::max({error, std::abs(previous[0] / previous[3] - (2.0 * u - 1.0)), std::abs(previous[1] / previous[3] - (1.0 - 2.0 * v))});
               // Its depth is the previous view's
               error = std::max(error, std::abs(previous[2] / previous[3] - (low.projection_matrix_z.w / (w / length) - low.projection_matrix_z.z)));
               largest = std::max(largest, std::abs(previous[0] / previous[3] - x));
               const Point back = Transform(previous, camera->prev_clip_to_clip);
               back_error = std::max({back_error, std::abs(back[0] / back[3] - x), std::abs(back[1] / back[3] - y)});
               const Point world = {(low.view_origin.x + offset[0]) * METERS, (low.view_origin.y + offset[1]) * METERS, (low.view_origin.z + offset[2]) * METERS, 1.0};
               const Point drawn = Transform(Transform(world, camera->world_to_view), camera->view_to_clip);
               view_error = std::max({view_error, std::abs(drawn[0] / drawn[3] - x), std::abs(drawn[1] / drawn[3] - y), std::abs(drawn[2] / drawn[3] - clip[2] / depth)});
            }
         }
      }
      Check("clip space to the previous one's: where the game's rows put it", error < 2e-4 && largest > 0.05);
      Check("and back", back_error < 2e-3);
      Check("the world through the view and the projection", view_error < 2e-3);
   }
   SetPrevious(&inputs, inputs.low, 1.f);
   const auto still = Doom::FindCamera(inputs, METERS);
   bool identity = still.has_value();
   for (size_t i = 0; still && i < 16; i++)
      identity &= IsNear(still->clip_to_prev_clip[i], i % 5 == 0 ? 1.f : 0.f, 1e-3f);
   Check("a still camera: the identity", identity);
   Check("no matrices from empty constants, nor without the previous frame's", !Doom::FindCamera({}, METERS) && !Doom::FindCamera({.low = inputs.low}, METERS));
}

void CheckPause(const wchar_t* executable)
{
   constexpr uint32_t OFFSET = 0x1234;
   auto* game = static_cast<std::byte*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   const std::byte* pointer = game;
   const Doom::PauseLocation location = {.game = reinterpret_cast<const std::byte*>(&pointer), .paused_time = OFFSET};
   const auto is_paused = [&](int32_t paused_time) {
      std::memcpy(game + OFFSET, &paused_time, sizeof(paused_time));
      return Doom::IsPaused(location);
   };
   Check("paused with a time, the first frame's 0 too, and not at -1", is_paused(123456) && is_paused(0) && !is_paused(-1));
   is_paused(123456);
   pointer = nullptr;
   Check("not paused without a game", !Doom::IsPaused(location));
   pointer = game;
   VirtualFree(game, 0, MEM_RELEASE);
   Check("not paused, nor a crash, when the game was freed", !Doom::IsPaused(location));
   Check("not paused where the pause wasn't found", !Doom::IsPaused(Doom::FindPause()));
   if (!executable)
      return;
   // Only mapped: none of its code runs
   const HMODULE module = LoadLibraryExW(executable, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   const Doom::PauseLocation found = module ? Doom::FindPause(module) : Doom::PauseLocation();
   Check("the pause in the game's executable", found.game == reinterpret_cast<const std::byte*>(module) + 0x5D50870 && found.paused_time == 0x49C4C0);
}
} // namespace

int wmain(int count, wchar_t** arguments)
{
   constexpr float DEGREES = 57.29578f;
   bool phases = true, jitters = true;
   for (uint32_t i = 0; i < KERNELS.size(); i++)
   {
      phases &= Doom::FindJitterPhase(GetConstants(KERNELS[i])) == i;
      const Doom::float2 jitter = Doom::GetJitter(i);
      jitters &= IsNear(jitter.x, JITTERS[i].x, 1e-6f) && IsNear(jitter.y, JITTERS[i].y, 1e-6f);
   }
   Check("the phase from the game's weights, all 8", phases);
   Check("the jitter of each phase", jitters);
   Kernel centered;
   for (int i = 0; i < 9; i++)
      centered[i] = std::exp(-float((i % 3 - 1) * (i % 3 - 1) + (i / 3 - 1) * (i / 3 - 1))) / 3.f;
   Check("no phase without jitter", !Doom::FindJitterPhase(GetConstants(centered)));
   Check("no phase from empty weights", !Doom::FindJitterPhase({}));
   Kernel broken = KERNELS[0];
   broken[5] = std::numeric_limits<float>::quiet_NaN();
   Check("no phase from NaN", !Doom::FindJitterPhase(GetConstants(broken)));

   // As captured, w included: they are the next vector's x
   const Doom::TaaLowFrequency captured = {.projection_matrix_z = {0.f, 0.f, -1.00004172f, -3.00012517f},
      .frustum_top_left = {0.946947f, -1.4607f, 0.809072f, -1.69817f},
      .frustum_top_right = {-1.69817f, -0.382842f, 0.809072f, 0.943459f},
      .frustum_bottom_left = {0.943459f, -1.46926f, -0.797567f, -1.70166f},
      .frustum_bottom_right = {-1.70166f, -0.391401f, -0.797567f, -1.f}};
   const auto projection = Doom::FindProjection(captured);
   Check("the captured view: 77.6 degrees, near 3, far 72000", projection && IsNear(projection->vertical_fov * DEGREES, 77.6f, 0.1f) && IsNear(projection->near_plane, 3.f, 1e-3f) && IsNear(projection->far_plane, 72000.f, 500.f));
   bool fovs = true;
   for (const float degrees : {36.7f, 77.6f, 100.f})
   {
      const auto view = Doom::FindProjection(GetView(degrees / DEGREES));
      fovs &= view && IsNear(view->vertical_fov * DEGREES, degrees, 0.01f);
   }
   Check("a turned view: the scope's 36.7 degrees, 77.6 and 100", fovs);
   // Terms of about 1e8 that leave 0.5: a float has steps of 8 there
   Doom::TaaHighFrequency far_away = {};
   far_away.previous_view_projection = {{{8192.5f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 2.f}, {}}};
   const Doom::float4 origin = Doom::GetPreviousOrigin(far_away, {.view_origin = {16385.f, -134234112.f, 3.f, 1.f}});
   Check("the previous origin, in doubles", origin == Doom::float4{0.5f, 5.f, 0.f, 0.f});
   Check("no projection from empty constants", !Doom::FindProjection({}));
   CheckCamera();
   CheckPause(count > 1 ? arguments[1] : nullptr);
   return failures;
}
