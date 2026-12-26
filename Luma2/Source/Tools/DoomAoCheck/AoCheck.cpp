// The C++ side of DOOM (2016)'s ambient occlusion, without a GPU: AmbientOcclusion.hpp. With arguments it writes what the mod and Core make of a
// row of frames, for the shaders' check: AoCheck <file with both constant buffers and whether there's a velocity, per frame> <width> <height>
// <method> <quality, -1: the mod's> <1: at the scene's size, not at half of it> <file for the mod's constant buffer and Core's, per frame, then its
// table>. Prints a frame's size, denoise passes, noise index and whether its history restarts.
#include "AmbientOcclusion.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

using Doom::AoFallback;

namespace {
int failures = 0;

void Check(const char* name, bool passed)
{
   printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

struct Constants
{
   Doom::SsdoHighFrequency high;
   Doom::SsdoLowFrequency low;
};

// At 1920x1080 in 3840x2160
Constants MakeConstants(float near_plane = 3.f, float far_plane = 72000.f)
{
   const float range = far_plane - near_plane;
   Constants constants = {};
   constants.high = {.render_position_to_view_texture = {0.f, 0.f, 1.f / 1920.f, 1.f / 1080.f}, .ssdo_parms = {1.f, 10000.f, 0.f, 0.f}, .ssdo_parms_2 = {12.8f, 64.f, 1.f, 4.f}};
   constants.low = {.projection_matrix_z = {0.f, 0.f, -far_plane / range, -far_plane * near_plane / range},
      .inverse_view_matrix = {{{1.f, 0.f, 0.f, 0.f}, {0.f, 1.f, 0.f, 0.f}, {0.f, 0.f, 1.f, 0.f}}},
      .resolution_scale = {0.5f, 0.5f, 2.f, 2.f},
      .packed_inverse_projection = {{{2.f, -1.f, -1.f, 0.5f}, {-1.f, 1.f, -1.f, 0.f}}}};
   return constants;
}

bool Refuses(const Constants& constants, AoFallback reason)
{
   const auto view = Doom::FindAoView(constants.high, constants.low, {3840, 2160}, Doom::AmbientOcclusion::XeGTAO);
   return !view && reason == view.error();
}

// One after the other, as Main.cpp's DrawAmbientOcclusion and Core's Vulkan::Draw do
int WriteInputs(char** arguments)
{
   struct Frame
   {
      Constants constants;
      std::array<uint32_t, 4> has_velocity;
   };

   std::ifstream source(arguments[1], std::ios::binary);
   std::ofstream file(arguments[7], std::ios::binary);
   const auto method = Doom::AmbientOcclusion(std::atoi(arguments[4]));
   Doom::AoHistory history;
   uint64_t index = 0;
   for (Frame frame; source.read(reinterpret_cast<char*>(&frame), sizeof(frame));)
   {
      const auto& [high, low] = frame.constants;
      auto view = Doom::FindAoView(high, low, {uint32_t(std::atoi(arguments[2])), uint32_t(std::atoi(arguments[3]))}, method);
      if (!view)
      {
         printf("%s\n", Doom::AO_FALLBACK_NAMES[size_t(view.error())].data());
         return 1;
      }
      auto& [inputs, params] = *view;
      if (const int quality = std::atoi(arguments[5]); quality >= 0)
         params.quality = Doom::XeGTAO::Quality(quality);
      if (std::atoi(arguments[6]) != 0)
      {
         params.width = inputs.scene_size.x;
         params.height = inputs.scene_size.y;
         params.ndc_to_view_mul = {inputs.uv_to_view.x, inputs.uv_to_view.y};
      }
      if (frame.has_velocity[0])
         inputs.velocity_scale = {low.resolution_scale.z, low.resolution_scale.w};
      const Doom::XeGTAO::Temporal temporal =
         history.Advance({.inverse_view_matrix = low.inverse_view_matrix, .ndc_to_view_mul = params.ndc_to_view_mul, .scene_size = inputs.scene_size, .method = method, .index = index++});
      params.noise_index = history.GetNoiseIndex();
      if (!Doom::XeGTAO::Valid(params) || !Doom::XeGTAO::Valid(temporal))
      {
         printf("Core doesn't take the parameters\n");
         return 1;
      }
      const Doom::XeGTAO::TemporalPassConstants core = Doom::XeGTAO::TemporalParameters(params, temporal, true, temporal.reset);
      file.write(reinterpret_cast<const char*>(&inputs), sizeof(inputs));
      file.write(reinterpret_cast<const char*>(&core), sizeof(core));
      printf("%u %u %u %u %d\n", params.width, params.height, params.denoise_passes, params.noise_index, temporal.reset);
   }
   const auto lut = Doom::XeGTAO::HilbertLut();
   file.write(reinterpret_cast<const char*>(lut.data()), sizeof(lut));
   return 0;
}

// When the history restarts, and what it takes from one frame to the next
void CheckHistory()
{
   constexpr Doom::AoFrame FRAME = {.inverse_view_matrix = {{{0.f, 0.f, 1.f, 1000.f}, {-1.f, 0.f, 0.f, 2000.f}, {0.f, 1.f, 0.f, 90.f}}}, .ndc_to_view_mul = {2.f, -1.f}, .scene_size = {1920, 1080}, .method = Doom::AmbientOcclusion::XeGTAO, .index = 10};
   Doom::AoHistory history;
   Check("the history starts with the first frame", history.Advance(FRAME).reset);
   const uint32_t noise = history.GetNoiseIndex();
   Doom::AoFrame next = FRAME;
   next.index++;
   // The camera looks along the world's -x: 10 units on
   next.inverse_view_matrix[0].w -= 10.f;
   const Doom::XeGTAO::Temporal temporal = history.Advance(next);
   const auto& m = temporal.view_to_previous;
   Check("the next one goes on, with the next noise", !temporal.reset && history.GetNoiseIndex() == noise + 1 && Doom::XeGTAO::Valid(temporal));
   Check("a step forward: everything was 10 units farther", std::abs(m[0] - 1.f) < 1e-6f && std::abs(m[5] - 1.f) < 1e-6f && std::abs(m[10] - 1.f) < 1e-6f && std::abs(m[3]) < 1e-4f && std::abs(m[7]) < 1e-4f && std::abs(m[11] - 10.f) < 1e-4f);
   const auto restarts = [&](auto change) {
      Doom::AoHistory changed;
      changed.Advance(FRAME);
      Doom::AoFrame frame = FRAME;
      frame.index++;
      change(frame);
      return changed.Advance(frame).reset;
   };
   Check("it goes on if nothing changes", !restarts([](Doom::AoFrame&) {}));
   Check("restarts: another scene size", restarts([](Doom::AoFrame& frame) { frame.scene_size.x -= 2; }));
   Check("restarts: the other method", restarts([](Doom::AoFrame& frame) { frame.method = Doom::AmbientOcclusion::GTVBAO; }));
   Check("restarts: the pause", restarts([](Doom::AoFrame& frame) { frame.is_paused = true; }));
   Check("restarts: frames without it", restarts([](Doom::AoFrame& frame) { frame.index += 2; }));
   Check("restarts: the camera is elsewhere", restarts([](Doom::AoFrame& frame) { frame.inverse_view_matrix[1].w += 200.f; }));
   Check("restarts: it looks elsewhere", restarts([](Doom::AoFrame& frame) { frame.inverse_view_matrix = {{{1.f, 0.f, 0.f, 1000.f}, {0.f, 0.f, 1.f, 2000.f}, {0.f, 1.f, 0.f, 90.f}}}; }));
   Check("restarts: a camera that isn't a number", restarts([](Doom::AoFrame& frame) { frame.inverse_view_matrix[0].w = std::nanf(""); }));
   history.Drop();
   Check("restarts: after Drop", history.Advance(next).reset);
}
} // namespace

int main(int count, char** arguments)
{
   if (count == 8)
      return WriteInputs(arguments);
   const Constants constants = MakeConstants();
   const auto view = Doom::FindAoView(constants.high, constants.low, {3840, 2160}, Doom::AmbientOcclusion::XeGTAO);
   Check("the scene's size is the rendered one", view && view->inputs.scene_size.x == 1920 && view->inputs.scene_size.y == 1080 && view->params.width == 960 && view->params.height == 540);
   Constants odd = constants;
   odd.low.resolution_scale = {0.58f, 0.58f, 1.f / 0.58f, 1.f / 0.58f};
   const auto odd_view = Doom::FindAoView(odd.high, odd.low, {3840, 2160}, Doom::AmbientOcclusion::XeGTAO);
   Check("the scene's size is truncated", odd_view && odd_view->inputs.scene_size.x == 2227 && odd_view->inputs.scene_size.y == 1252);
   const auto to_edge = [&](size_t i, uint32_t side) { return odd_view->params.ndc_to_view_mul[i] * (float(side) + 0.5f) / float(i ? odd_view->params.height : odd_view->params.width) + odd_view->params.ndc_to_view_add[i]; };
   Check("half of it is rounded up, with the middle of each 2x2 where it is in the scene", odd_view && odd_view->params.width == 1114 && odd_view->params.height == 626 && std::abs(to_edge(0, 1113) - 1.f) < 1e-3f && std::abs(to_edge(1, 0) - (0.5f - 1.f / 1252.f)) < 1e-6f);
   Check("the arms: the first tenth of the depth, their radius scaled as they are", view && std::abs(view->inputs.arms_depth - 0.1f) < 1e-6f && view->inputs.arms_limit < view->params.near_radius_depth && std::abs(view->params.near_radius / view->inputs.arms_scale - 4.f * Doom::XEGTAO_TUNING.arms_radius) < 1e-4f);
   const Constants near_view = MakeConstants(0.75f);
   Check("a nearer near plane is taken", Doom::FindAoView(near_view.high, near_view.low, {3840, 2160}, Doom::AmbientOcclusion::XeGTAO).has_value());

   Constants wrong = constants;
   wrong.low.projection_matrix_z = {};
   Check("refused: no projection", Refuses(wrong, AoFallback::Projection));
   wrong = constants;
   wrong.low.projection_matrix_z = {0.f, 0.f, 0.00004f, 3.f};
   Check("refused: a reversed projection", Refuses(wrong, AoFallback::Projection));
   wrong = constants;
   wrong.low.packed_inverse_projection[0].x = std::nanf("");
   Check("refused: a projection that isn't a number", Refuses(wrong, AoFallback::Projection));
   for (const float scale : {0.f, 1.5f, std::nanf("")})
   {
      Constants wrong_x = constants, wrong_y = constants;
      wrong_x.low.resolution_scale.x = scale;
      wrong_y.low.resolution_scale.y = scale;
      Check("refused: a resolution scale out of (0, 1]", Refuses(wrong_x, AoFallback::Scale) && Refuses(wrong_y, AoFallback::Scale));
   }
   wrong = constants;
   wrong.high.ssdo_parms_2.w = 0.f;
   Check("refused: no radius for the arms", Refuses(wrong, AoFallback::Radii));
   wrong = constants;
   wrong.high.render_position_to_view_texture.x = 0.1f;
   Check("refused: a view elsewhere in the target", Refuses(wrong, AoFallback::Corner));

   Check("half of an even and an odd size, rounded either way", Doom::IsHalfSize({1920, 1080}, {3840, 2160}) && Doom::IsHalfSize({683, 384}, {1366, 768}) && Doom::IsHalfSize({853, 480}, {1707, 960}) && Doom::IsHalfSize({854, 480}, {1707, 960}));
   Check("another size isn't half", !Doom::IsHalfSize({3840, 2160}, {3840, 2160}) && !Doom::IsHalfSize({960, 540}, {3840, 2160}) && !Doom::IsHalfSize({1921, 1080}, {3840, 2160}));

   // What the callback gives up on, the game draws then
   constexpr Doom::AoImage FULL = {.size = {3840, 2160}}, HALF = {.size = {1920, 1080}}, NONE = {}, SAMPLES = {.size = {3840, 2160}, .is_single_sample = false};
   Check("the game's images are taken", Doom::CheckAoImages({FULL, FULL, FULL}, HALF, true) == AoFallback::None);
   Check("refused: nothing bound", Doom::CheckAoImages({NONE, NONE, NONE}, NONE, true) == AoFallback::Sources);
   for (size_t i = 0; i < 3; i++)
   {
      for (const Doom::AoImage& bad : {NONE, HALF, SAMPLES})
      {
         std::array sources = {FULL, FULL, FULL};
         sources[i] = bad;
         Check("refused: a source that is missing, smaller or multisampled", Doom::CheckAoImages(sources, HALF, true) == AoFallback::Sources);
      }
   }
   const auto refuses_target = [&](const Doom::AoImage& target, bool is_r8) { return Doom::CheckAoImages({FULL, FULL, FULL}, target, is_r8) == AoFallback::Target; };
   Check("refused: a target that is missing, of another size, multisampled or not R8", refuses_target(NONE, true) && refuses_target(FULL, true) && refuses_target({.size = HALF.size, .is_single_sample = false}, true) && refuses_target(HALF, false));
   CheckHistory();
   printf("%d failed\n", failures);
   return failures;
}
