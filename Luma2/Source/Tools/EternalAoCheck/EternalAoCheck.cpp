// The C++ side of DOOM Eternal's ambient occlusion, AmbientOcclusion.hpp, without a GPU. With arguments it writes what the mod and Core make of a row of
// frames, for the shaders' check: EternalAoCheck <file with the frames> <file for the mod's constant buffer and Core's, per frame, then its table>. Prints a
// frame's size, denoise passes, noise index and whether its history restarts, or why the game's occlusion stays. Without them: the checks, after the
// offsets and bindings that Check.py compares with the game's shaders.
#include "AmbientOcclusion.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <random>

using DoomEternal::AmbientOcclusion;
using DoomEternal::AoFallback;
using DoomEternal::float4;

namespace {
int failures = 0;

void Check(const char* name, bool passed)
{
   printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

struct Frame
{
   DoomEternal::AoConstants constants;
   DoomEternal::uint2 size, scene_size;
   uint32_t has_velocity, index;
   float radius, gun_radius, power, thickness, falloff; // The last one: negative for the mod's
   int32_t quality; // Negative for the mod's
   DoomEternal::AmbientOcclusion method;
};

int WriteInputs(char** arguments)
{
   std::ifstream source(arguments[1], std::ios::binary);
   std::ofstream file(arguments[2], std::ios::binary);
   DoomEternal::AoHistory history;
   for (Frame frame; source.read(reinterpret_cast<char*>(&frame), sizeof(frame));)
   {
      auto view = DoomEternal::FindAoView(frame.constants, frame.size, frame.scene_size, frame.has_velocity != 0, frame.method, {.radius = frame.radius, .gun_radius = frame.gun_radius, .power = frame.power, .thickness = frame.thickness});
      if (!view)
      {
         printf("fallback %s\n", DoomEternal::AO_FALLBACK_NAMES[size_t(view.error())].data());
         history.Drop();
         continue;
      }
      auto& [inputs, params] = *view;
      if (frame.falloff >= 0.f)
         params.falloff_range = frame.falloff;
      if (frame.quality >= 0)
         params.quality = DoomEternal::XeGTAO::Quality(frame.quality);
      const DoomEternal::XeGTAO::Temporal temporal = history.Advance({.inverse_view_matrix = frame.constants.inverse_view_matrix, .ndc_to_view_mul = params.ndc_to_view_mul, .size = frame.size, .method = frame.method, .index = frame.index});
      params.noise_index = history.GetNoiseIndex();
      if (!DoomEternal::XeGTAO::Valid(params) || !DoomEternal::XeGTAO::Valid(temporal))
      {
         printf("Core doesn't take the parameters\n");
         return 1;
      }
      const auto core = DoomEternal::XeGTAO::TemporalParameters(params, temporal, true, temporal.reset);
      file.write(reinterpret_cast<const char*>(&inputs), sizeof(inputs));
      file.write(reinterpret_cast<const char*>(&core), sizeof(core));
      printf("%u %u %u %u %d\n", params.width, params.height, params.denoise_passes, params.noise_index, temporal.reset);
   }
   const auto lut = DoomEternal::XeGTAO::HilbertLut();
   file.write(reinterpret_cast<const char*>(lut.data()), sizeof(lut));
   return 0;
}

// Of the game's frame in images_before_raw.json
constexpr DoomEternal::AoConstants CONSTANTS = {.projection_matrix_z = {0.f, 0.f, -1.00001f, -0.0600004f},
   .projection_matrix_y = {0.f, 1.24481f, 0.f, 0.f},
   .render_view_size = {3840.f, 2160.f, 0.f, 0.f},
   .ssdo_parms_2 = {0.f, 0.f, 10000.f, 0.f},
   .packed_inverse_projection = {{{2.8563f, -1.60667f, -1.42815f, 0.803333f}, {-16.6666f, 16.6667f, -1.f, 0.f}}},
   .inverse_view_matrix = {{{-0.858971f, -0.00821643f, -0.511958f, -26.4376f}, {-0.512024f, 0.0137839f, 0.858861f, 222.615f}, {0.f, 0.999871f, -0.016047f, 288.306f}}},
   .weapon_depth_end = 0.769235f,
   .weapon_depth_bias = 0.2f};
constexpr DoomEternal::uint2 HALF = {1920, 1080}, FULL = {3840, 2160};

void PrintLayout()
{
   using DoomEternal::AoConstants;
   for (const auto& [name, offset] : {std::pair{"projectionmatrixz", offsetof(AoConstants, projection_matrix_z)}, {"projectionmatrixy", offsetof(AoConstants, projection_matrix_y)}, {"renderviewsize", offsetof(AoConstants, render_view_size)}, {"ssdoparms2", offsetof(AoConstants, ssdo_parms_2)}, {"packedinverseprojection0", offsetof(AoConstants, packed_inverse_projection)}, {"packedinverseprojection1", offsetof(AoConstants, packed_inverse_projection) + 16}, {"framenumber", offsetof(AoConstants, frame_number)}, {"inverseviewmatrixx", offsetof(AoConstants, inverse_view_matrix)}, {"inverseviewmatrixy", offsetof(AoConstants, inverse_view_matrix) + 16}, {"inverseviewmatrixz", offsetof(AoConstants, inverse_view_matrix) + 32}, {"customviewprojectiondepthrangendc", offsetof(AoConstants, weapon_depth_end)}, {"customviewprojectiondepthbias", offsetof(AoConstants, weapon_depth_bias)}})
      printf("offset %s %zu\n", name, offset);
   for (const auto& [name, binding] : {std::pair{"AO_GEO_IDS", DoomEternal::AO_GEO_IDS}, {"AO_FILLED_VELOCITY", DoomEternal::AO_FILLED_VELOCITY}, {"AO_CONSTANTS", DoomEternal::AO_CONSTANTS}, {"AO_HALF_DEPTH", DoomEternal::AO_HALF_DEPTH}, {"AO_OUTPUT", DoomEternal::AO_OUTPUT}, {"AO_TEMPORAL_OUTPUT", DoomEternal::AO_TEMPORAL_OUTPUT}})
      printf("binding %s %u %u\n", name, binding.set, binding.binding);
}

void CheckView()
{
   const auto view = DoomEternal::FindAoView(CONSTANTS, HALF, FULL, true, AmbientOcclusion::XeGTAO);
   Check("the game's frame: its depth is 0.06 m / (depth + 0.00001)", view && std::abs(view->inputs.depth_projection.x - 0.0600004f) < 1e-7f && std::abs(view->inputs.depth_projection.y - 1e-5f) < 1e-7f);
   Check("and its field of view is the projection's", view && std::abs(view->params.ndc_to_view_mul[0] - 2.8563f) < 1e-5f && std::abs(view->params.ndc_to_view_mul[1] + 2.f / 1.24481f) < 1e-4f && std::abs(view->params.ndc_to_view_add[1] - 1.f / 1.24481f) < 1e-4f);
   // The gun's from 0.16 to 0.72 m
   const auto to_core = [&](float length) { return length * view->inputs.gun_scale; };
   Check("the gun's depths are in front of the near plane, a world as near isn't", view && 0.06f / 0.72f > view->inputs.gun_min_depth && to_core(0.72f) < view->params.near_radius_depth && to_core(1.9f) < view->params.near_radius_depth && view->params.near_radius_depth < 0.06f);
   Check("the gun's radius is scaled as its depth", view && std::abs(view->params.near_radius / view->inputs.gun_scale / DoomEternal::XEGTAO_TUNING.gun_radius - 1.f) < 1e-5f);
   const auto other = DoomEternal::FindAoView(CONSTANTS, HALF, FULL, true, AmbientOcclusion::GTVBAO);
   Check("each method has Core's mode and its own radius", view && other && view->params.mode == DoomEternal::XeGTAO::Mode::XeGTAO && other->params.mode == DoomEternal::XeGTAO::Mode::GTVBAO && view->params.effect_radius == DoomEternal::XEGTAO_TUNING.radius && other->params.effect_radius == DoomEternal::GTVBAO_TUNING.radius && other->params.gtvbao_thickness == DoomEternal::GTVBAO_TUNING.thickness);

   const auto refuses = [](auto change, AoFallback reason) {
      DoomEternal::AoConstants constants = CONSTANTS;
      change(constants);
      const auto found = DoomEternal::FindAoView(constants, HALF, FULL, true, AmbientOcclusion::XeGTAO);
      return !found && found.error() == reason;
   };
   constexpr float NOT_A_NUMBER = std::numeric_limits<float>::quiet_NaN(), ENDLESS = std::numeric_limits<float>::infinity();
   bool projection = refuses([](auto& constants) { constants = {}; }, AoFallback::Projection);
   for (const float wrong : {NOT_A_NUMBER, ENDLESS, 0.f})
   {
      projection = projection && refuses([&](auto& constants) { constants.projection_matrix_z.w = wrong; }, AoFallback::Projection) && refuses([&](auto& constants) { constants.packed_inverse_projection[1].z = wrong; }, AoFallback::Projection);
      projection = projection && refuses([&](auto& constants) { constants.packed_inverse_projection[0].x = wrong; }, AoFallback::Projection) && refuses([&](auto& constants) { constants.packed_inverse_projection[0].y = wrong; }, AoFallback::Projection);
      Check("refused: a distance that is no distance", wrong == ENDLESS || refuses([&](auto& constants) { constants.ssdo_parms_2.z = wrong; }, AoFallback::Distance));
   }
   Check("refused: a projection that isn't a number, or none", projection);
   DoomEternal::AoConstants no_gun = CONSTANTS;
   no_gun.weapon_depth_end = 0.f;
   const auto without = DoomEternal::FindAoView(no_gun, HALF, FULL, true, AmbientOcclusion::XeGTAO);
   Check("without the gun's range no depth is the gun's", without && without->inputs.gun_min_depth == 1.f && without->params.near_radius_depth == 0.f);

   constexpr DoomEternal::AoImage HALF_IMAGE = {.size = HALF}, FULL_IMAGE = {.size = FULL}, NONE = {};
   Check("the game's images are taken", DoomEternal::CheckAoImages(HALF_IMAGE, FULL_IMAGE, HALF_IMAGE) == AoFallback::None);
   Check("refused: no image, an unknown layout, other sizes", DoomEternal::CheckAoImages(NONE, FULL_IMAGE, HALF_IMAGE) == AoFallback::Images && DoomEternal::CheckAoImages(HALF_IMAGE, {.size = FULL, .has_layout = false}, HALF_IMAGE) == AoFallback::Layouts && DoomEternal::CheckAoImages(HALF_IMAGE, HALF_IMAGE, HALF_IMAGE) == AoFallback::Sizes && DoomEternal::CheckAoImages(HALF_IMAGE, FULL_IMAGE, {.size = {960, 540}}) == AoFallback::Sizes);
   Check("half of an odd size, rounded either way", DoomEternal::IsHalfSize({853, 480}, {1707, 960}) && DoomEternal::IsHalfSize({854, 480}, {1707, 960}) && !DoomEternal::IsHalfSize({852, 480}, {1707, 960}));

   DoomEternal::AoRetry retry;
   retry.Fail(AoFallback::Shaders, 1000);
   Check("the game's stays for 60 frames after a failure", retry.GetReason(1001) == AoFallback::Shaders && retry.GetReason(1059) == AoFallback::Shaders && retry.GetReason(1060) == AoFallback::None);
}

struct Camera
{
   std::array<std::array<double, 3>, 3> axes; // Right, up, back in the world
   std::array<double, 3> origin;
   DoomEternal::AoFrame frame;
};

Camera MakeCamera(double yaw, double pitch, std::array<double, 3> origin)
{
   const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
   Camera camera = {.axes = {{{cy, sy, 0.0}, {sy * sp, -cy * sp, cp}, {sy * cp, -cy * cp, -sp}}}, .origin = origin, .frame = {.ndc_to_view_mul = {2.f, -1.f}, .size = HALF, .index = 10}};
   for (size_t i = 0; i < 3; i++)
      camera.frame.inverse_view_matrix[i] = {float(camera.axes[0][i]), float(camera.axes[1][i]), float(camera.axes[2][i]), float(origin[i])};
   return camera;
}

// The world's point in Core's view space
std::array<double, 3> ToView(const Camera& camera, const std::array<double, 3>& point)
{
   std::array<double, 3> view = {};
   for (size_t axis = 0; axis < 3; axis++)
   {
      for (size_t i = 0; i < 3; i++)
         view[axis] += camera.axes[axis][i] * (point[i] - camera.origin[i]);
   }
   view[2] = -view[2];
   return view;
}

void CheckHistory()
{
   std::mt19937 random(7);
   std::uniform_real_distribution<double> range(-1.0, 1.0);
   double worst = 0.0;
   for (int i = 0; i < 2000; i++)
   {
      const double yaw = range(random) * 3.0, pitch = range(random) * 1.2;
      const std::array origin = {range(random) * 2000.0, range(random) * 2000.0, range(random) * 500.0};
      const Camera last = MakeCamera(yaw, pitch, origin);
      Camera next = MakeCamera(yaw + range(random) * 0.2, pitch + range(random) * 0.1, {origin[0] + range(random), origin[1] + range(random), origin[2] + range(random)});
      next.frame.index++;
      // The matrix has the origins as the game gives them, in floats
      Camera last_rounded = last, next_rounded = next;
      for (size_t axis = 0; axis < 3; axis++)
      {
         last_rounded.origin[axis] = last.frame.inverse_view_matrix[axis].w;
         next_rounded.origin[axis] = next.frame.inverse_view_matrix[axis].w;
      }
      const std::array point = {next.origin[0] + range(random) * 20.0, next.origin[1] + range(random) * 20.0, next.origin[2] + range(random) * 20.0};
      const std::array<double, 3> from = ToView(next_rounded, point), to = ToView(last_rounded, point);
      const auto matrix = DoomEternal::GetViewToPrevious(last.frame, next.frame);
      for (size_t row = 0; row < 3; row++)
         worst = std::max(worst, std::abs(matrix[row * 4] * from[0] + matrix[row * 4 + 1] * from[1] + matrix[row * 4 + 2] * from[2] + matrix[row * 4 + 3] - to[row]));
   }
   char text[128];
   snprintf(text, sizeof(text), "a point of this view is where the last one had it: off by %.1e m", worst);
   Check(text, worst < 2e-5);

   const DoomEternal::AoFrame frame = MakeCamera(0.3, 0.1, {100.0, 200.0, 3.0}).frame;
   DoomEternal::AoHistory history;
   Check("the history starts with the first frame", history.Advance(frame).reset);
   const uint32_t noise = history.GetNoiseIndex();
   DoomEternal::AoFrame next = frame;
   next.index++;
   Check("the next one goes on, with the next noise", !history.Advance(next).reset && history.GetNoiseIndex() == noise + 1);
   const auto restarts = [&](auto change) {
      DoomEternal::AoHistory changed;
      changed.Advance(frame);
      DoomEternal::AoFrame after = frame;
      after.index++;
      change(after);
      const auto temporal = changed.Advance(after);
      return temporal.reset || !DoomEternal::XeGTAO::Valid(temporal);
   };
   Check("it goes on with a present between the frames, at another size, after a step or a fast turn", !restarts([](auto& after) { after.index++; }) && !restarts([](auto& after) { after.size = {960, 540}; }) && !restarts([](auto& after) { after.inverse_view_matrix[0].w += 1.f; }) && !restarts([](auto& after) { after = MakeCamera(0.3 + 0.6, 0.1, {100.0, 200.0, 3.0}).frame; after.index++; }));
   Check("it restarts after frames without it, the other method, a teleport, a cut to another direction, a camera that isn't a number", restarts([](auto& after) { after.index += 2; }) && restarts([](auto& after) { after.method = AmbientOcclusion::GTVBAO; }) && restarts([](auto& after) { after.inverse_view_matrix[1].w += 5.f; }) && restarts([](auto& after) { after = MakeCamera(0.3 + 1.0, 0.1, {100.0, 200.0, 3.0}).frame; after.index++; }) && restarts([](auto& after) { after.inverse_view_matrix[2].w = std::numeric_limits<float>::quiet_NaN(); }) && restarts([](auto& after) { after.inverse_view_matrix[0].z = std::numeric_limits<float>::quiet_NaN(); }));
   history.Drop();
   next.index++;
   Check("and after Drop", history.Advance(next).reset);
}
} // namespace

int main(int count, char** arguments)
{
   if (count == 3)
      return WriteInputs(arguments);
   PrintLayout();
   CheckView();
   CheckHistory();
   return failures;
}
