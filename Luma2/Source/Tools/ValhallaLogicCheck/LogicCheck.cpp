// What Luma decides at Assassin's Creed Valhalla's TAA (TaaLogic.hpp), on constants captured from the game (Frames.bin) and on made up sequences of draws: the
// camera's motion against the sky pass's own steps (0xA197DFD1) and against a known turn, the depths against the game's projections, who draws a frame, and
// when the upscaler starts over. Built and run by Check.py. Argument: the captured frames. Exit code: the failures.
#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <format>
#include <fstream>
#include <limits>
#include <numbers>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "TaaLogic.hpp"

namespace {
using namespace Valhalla::TaaLogic;
using Vector2 = std::array<double, 2>;
using Vector4 = std::array<double, 4>;

// TaaProbe's dump
struct Record
{
   uint64_t index = 0;
   uint64_t frame = 0;
   Constants constants;
   uint32_t has_taa = 0;
   uint32_t has_view = 0;
};

static_assert(sizeof(Record) == 1304);

int failures = 0;

void Report(const std::string& name, bool passed, const std::string& detail = {})
{
   std::printf("%s %s%s\n", passed ? "ok  " : "FAIL", name.c_str(), detail.empty() ? "" : std::format(" ({})", detail).c_str());
   failures += !passed;
}

// ---- The camera ----

// From a pixel to its last position, both in UV, step by step as the sky pass does it. That one has its device depth in c54.y.
Vector2 GetPreviousUv(const Constants& constants, Vector2 uv, double device_depth)
{
   const auto dot = [&](size_t row, const Vector4& vector) { return constants.view[row][0] * vector[0] + constants.view[row][1] * vector[1] + constants.view[row][2] * vector[2] + constants.view[row][3] * vector[3]; };
   const Vector4 clip = {uv[0] * 2.0 - 1.0, 1.0 - uv[1] * 2.0, device_depth, 1.0};
   const double w = dot(72, clip);
   const Vector4 view = {dot(69, clip) / w, dot(70, clip) / w, dot(71, clip) / w, 1.0};
   const Vector4 world = {dot(6, view), dot(7, view), dot(8, view), 1.0};
   const double previous_w = dot(41, world);
   return {dot(38, world) / previous_w * 0.5 + 0.5, dot(39, world) / previous_w * -0.5 + 0.5};
}

// As the shader does it, in floats: previous - current, in pixels. Of the sky, or with a linear depth.
Vector2 GetMotion(const Frame& frame, Vector2 uv, std::optional<float> depth = {})
{
   const float nearness = depth ? 1.f / *depth - frame.inputs[18] : 0.f;
   const float x = float(uv[0]) * 2.f - 1.f;
   const float y = float(uv[1]) * -2.f + 1.f;
   const auto dot = [&](size_t row) { return frame.inputs[row * 4] * x + frame.inputs[row * 4 + 1] * y + frame.inputs[row * 4 + 2] + frame.inputs[row * 4 + 3] * nearness; };
   const float w = dot(2);
   return {double((dot(0) / w * 0.5f + 0.5f - float(uv[0])) * frame.inputs[12]), double((dot(1) / w * -0.5f + 0.5f - float(uv[1])) * frame.inputs[13])};
}

template <typename Function>
void ForEachUv(const Function& function)
{
   for (int y = 0; y <= 8; y++)
   {
      for (int x = 0; x <= 8; x++)
         function(Vector2{x / 8.0, y / 8.0});
   }
}

double GetLargestMotion(const Frame& frame, std::optional<float> depth = {})
{
   double largest = 0.0;
   ForEachUv([&](Vector2 uv) {
      const Vector2 motion = GetMotion(frame, uv, depth);
      largest = std::max(largest, std::hypot(motion[0], motion[1]));
   });
   return largest;
}

// c2, c3: the camera's position now and in the last frame. c4, c5: its direction.
bool IsStill(const Constants& constants)
{
   return constants.view[2] == constants.view[3] && constants.view[4] == constants.view[5];
}

// Turned by an angle to the right or up. The view's axes are the columns of c6 to c8: right, up, backwards.
Constants Turn(Constants constants, size_t axis, double angle)
{
   for (size_t row = 6; row <= 8; row++)
   {
      const double side = constants.view[row][axis];
      const double forward = -constants.view[row][2];
      constants.view[row][axis] = float(std::cos(angle) * side - std::sin(angle) * forward);
      constants.view[row][2] = -float(std::cos(angle) * forward + std::sin(angle) * side);
   }
   return constants;
}

double GetFarDepth(const Constants& constants)
{
   const Row& c6 = constants.taa[6];
   return (double(c6[0]) - c6[1]) / (double(c6[2]) - c6[3]);
}

double GetDeviceDepth(const Constants& constants, double linear)
{
   const Row& c6 = constants.taa[6];
   return double(c6[3]) - c6[2] + (double(c6[0]) - c6[1]) / linear;
}

// The same with the world's origin at the last camera: thousands of units away from it, as in the game, floats only hold a position to a thousandth
Constants MoveOrigin(Constants constants)
{
   auto& view = constants.view;
   for (size_t i = 0; i < 3; i++)
   {
      view[2][i] -= view[3][i];
      view[3][i] = 0.f;
      view[6 + i][3] = view[2][i];
   }
   for (const size_t row : {38, 39, 41})
      view[row][3] = 0.f;
   return constants;
}

// What has no motion vectors and isn't the sky
void CheckNearMotion(const std::vector<Record>& records)
{
   double worst = 0.0;
   double worst_captured = 0.0;
   double worst_still = 0.0;
   double largest = 0.0; // That only the camera's way makes
   for (const Record& record : records)
   {
      const double far_depth = GetFarDepth(record.constants);
      const Constants moved = MoveOrigin(record.constants);
      const std::optional<Frame> captured = MakeFrame(record.constants, false, true);
      const std::optional<Frame> frame = MakeFrame(moved, false, true);
      if (!captured || !frame)
         return Report("every frame has a usable camera without motion vectors", false);
      for (const double part : {0.0, 0.25, 0.5, 0.75, 1.0})
      {
         // From twice the near plane, and not nearer than half a unit, to the far depth
         const double nearest = std::max(frame->near_plane * 2.0, 0.5);
         const float depth = float(nearest * std::pow(far_depth / nearest, part));
         ForEachUv([&](Vector2 uv) {
            const auto get_error = [&](const Constants& constants, const Frame& made, double rounding) {
               const Vector2 previous = GetPreviousUv(constants, uv, GetDeviceDepth(constants, depth));
               const Vector2 expected = {(previous[0] - uv[0]) * 3840.0, (previous[1] - uv[1]) * 2160.0};
               const Vector2 motion = GetMotion(made, uv, depth);
               return std::hypot(motion[0] - expected[0], motion[1] - expected[1]) / std::max(rounding, std::hypot(expected[0], expected[1]) / 100.0);
            };
            worst = std::max(worst, get_error(moved, *frame, 1.0));
            // Three thousandths of a unit, in pixels
            worst_captured = std::max(worst_captured, get_error(record.constants, *captured, 1.0 + 0.003 * 2500.0 / depth));
            const Vector2 sky = GetMotion(*frame, uv), here = GetMotion(*frame, uv, depth);
            if (std::hypot(sky[0], sky[1]) < 500.0)
               largest = std::max(largest, std::hypot(here[0] - sky[0], here[1] - sky[1]));
         });
         if (IsStill(record.constants))
            worst_still = std::max(worst_still, GetLargestMotion(*captured, depth));
      }
   }
   Report("camera motion at a pixel's own depth, on every frame", worst < 0.02 && largest > 20.0, std::format("{:.1e} px, up to {:.0f} more than the sky's", worst, largest));
   Report("also where the game has the camera, as far as its floats go", worst_captured < 1.5, std::format("{:.2f} of their rounding", worst_captured));
   Report("a still camera has none at any depth", worst_still < 0.01, std::format("{:.1e} px", worst_still));
}

void CheckMotion(const std::vector<Record>& records)
{
   double worst = 0.0;
   double worst_still = 0.0;
   double worst_direction = 0.0;
   size_t turning = 0;
   std::set<std::pair<float, float>> jitters;
   for (const Record& record : records)
   {
      const Constants& constants = record.constants;
      const std::optional<Frame> frame = MakeFrame(constants, true, true);
      if (!frame)
      {
         Report(std::format("frame {} has a usable camera", record.index), false);
         continue;
      }
      ForEachUv([&](Vector2 uv) {
         const Vector2 previous = GetPreviousUv(constants, uv, constants.view[54][1]);
         const Vector2 expected = {(previous[0] - uv[0]) * 3840.0, (previous[1] - uv[1]) * 2160.0};
         const Vector2 motion = GetMotion(*frame, uv);
         // After a scene switch it's thousands of pixels: a share of it there
         const double scale = std::max(1.0, std::hypot(expected[0], expected[1]) / 100.0);
         worst = std::max(worst, std::hypot(motion[0] - expected[0], motion[1] - expected[1]) / scale);
      });
      if (IsStill(constants))
      {
         worst_still = std::max(worst_still, GetLargestMotion(*frame));
         jitters.insert({frame->jitter[0], frame->jitter[1]});
      }
      // The real turns: at the centre, by the direction's change along the view's right
      const auto& view = constants.view;
      double turn = 0.0;
      double change = 0.0;
      for (size_t i = 0; i < 3; i++)
      {
         turn += (double(view[4][i]) - view[5][i]) * view[6 + i][0];
         change = std::max(change, std::abs(double(view[4][i]) - view[5][i]));
      }
      if (std::abs(turn) > 1e-4 && change < 0.01)
      {
         turning++;
         worst_direction = std::max(worst_direction, std::abs(GetMotion(*frame, {0.5, 0.5})[0] - turn / view[69][0] * 1920.0));
      }
   }
   Report("camera motion is the sky pass's on every frame", worst < 0.01, std::format("{:.1e} px", worst));
   Report("a still camera has none, whatever the jitter", worst_still < 0.01 && jitters.size() == 8, std::format("{:.1e} px, {} jitters", worst_still, jitters.size()));
   Report("captured turns to the side go the way of the camera's direction", turning >= 2 && worst_direction < 0.1, std::format("{} frames, {:.1e} px", turning, worst_direction));

   const auto still = std::ranges::find_if(records, [](const Record& record) { return IsStill(record.constants); });
   if (still == records.end())
      return Report("there is a still frame", false);
   // To the right: what's at the centre now was to its right. Up: it was above it.
   constexpr double ANGLE = std::numbers::pi / 180.0;
   const std::optional<Frame> right = MakeFrame(Turn(still->constants, 0, ANGLE), true, true);
   const std::optional<Frame> up = MakeFrame(Turn(still->constants, 1, ANGLE), true, true);
   const Vector2 pan = right ? GetMotion(*right, {0.5, 0.5}) : Vector2{};
   const Vector2 tilt = up ? GetMotion(*up, {0.5, 0.5}) : Vector2{};
   const double pan_expected = std::tan(ANGLE) / still->constants.view[69][0] * 1920.0;
   const double tilt_expected = -std::tan(ANGLE) / still->constants.view[70][1] * 1080.0;
   Report("one degree to the right", std::abs(pan[0] - pan_expected) < 0.1 && std::abs(pan[1]) < 0.1, std::format("{:.2f} {:.2f} px, expected {:.2f}", pan[0], pan[1], pan_expected));
   Report("one degree up", std::abs(tilt[1] - tilt_expected) < 0.1 && std::abs(tilt[0]) < 0.1, std::format("{:.2f} {:.2f} px, expected {:.2f}", tilt[0], tilt[1], tilt_expected));
}

// ---- The depth and the other constants ----

void CheckConstants(const std::vector<Record>& records)
{
   bool sky = true;
   bool nearer = true;
   bool depth = true;
   bool rest = true;
   std::set<int> planes;
   for (const Record& record : records)
   {
      const auto& taa = record.constants.taa;
      const std::optional<Frame> frame = MakeFrame(record.constants, true, true);
      if (!frame)
         continue;
      const auto& inputs = frame->inputs;
      const float game = (taa[6][0] - taa[6][1]) / (taa[6][2] - taa[6][3]);
      planes.insert(int(std::lround(game)));
      sky &= game >= inputs[16] && game * (1.f - 1e-4f) >= inputs[16];
      nearer &= game * 0.99f < inputs[16];
      // Where the game's own depth is 1. What is left of it at the far depth is near / far, as any infinite projection has there.
      const double near_depth = (double(taa[6][0]) - taa[6][1]) / (1.0 - (double(taa[6][3]) - taa[6][2]));
      depth &= std::abs(inputs[17] / near_depth - 1.0) < 1e-5 && inputs[17] == frame->near_plane && std::abs(inputs[18] * game - 1.f) < 1e-5f && frame->far_plane == FLT_MAX;
      rest &= inputs[12] == 3840.f && inputs[13] == 2160.f && inputs[14] == 1.f / 3840.f && inputs[15] == 1.f / 2160.f && inputs[19] == 1.f && inputs[20] == 1.f && inputs[21] == 0.9f && inputs[22] == 0.f && inputs[23] == 0.f;
      rest &= frame->encode == std::array<float, 4>{1.f, taa[4][0], taa[3][2], 0.f} && frame->jitter == std::array<float, 2>{taa[3][0], taa[3][1]} && !frame->has_new_history;
      rest &= std::abs(frame->vertical_fov - std::numbers::pi_v<float> / 4.f) < 0.01f || planes.contains(4576) || planes.contains(699);
   }
   Report("the sky's depth is the sky", sky);
   Report("a hundredth nearer isn't", nearer);
   Report("the depth and the camera are those of an infinite projection, from the game's near plane", depth);
   Report("the size, flags, noise, jitter and field of view", rest);
   Report("play, skill tree and map are there", planes.contains(32264) && planes.contains(699) && planes.contains(4576), std::format("{} projections", planes.size()));

   const auto find = [&](int plane) { return *std::ranges::find_if(records, [&](const Record& record) { const auto& c6 = record.constants.taa[6]; return std::lround((c6[0] - c6[1]) / (c6[2] - c6[3])) == plane; }); };
   const std::optional<Frame> play = MakeFrame(find(32264).constants, false, false);
   const std::optional<Frame> map = MakeFrame(find(4576).constants, true, true);
   Report("in play 32264 is the sky and the map's 4576 isn't", play && 32264.f >= play->inputs[16] && 4576.f < play->inputs[16]);
   Report("on the map 4576 is the sky and 4500 isn't", map && 4576.f >= map->inputs[16] && 4500.f < map->inputs[16]);
   Report("play: near 0.1. Map: near 500", play && map && std::abs(play->near_plane - 0.1f) < 1e-4f && std::abs(map->near_plane - 500.f) < 0.1f);
   Report("SDR and a placeholder in place of the motion vectors", play && play->inputs[19] == 0.f && play->inputs[20] == 0.f && play->encode[0] == 0.f);

   const auto refuses = [&](size_t row, size_t column, bool is_view, float value) {
      Constants broken = find(32264).constants;
      (is_view ? broken.view[row] : broken.taa[row])[column] = value;
      return !MakeFrame(broken, true, true);
   };
   constexpr float NOT_A_NUMBER = std::numeric_limits<float>::quiet_NaN();
   Report("a camera that isn't one", refuses(38, 0, true, NOT_A_NUMBER) && refuses(72, 3, true, std::numeric_limits<float>::infinity()) && refuses(70, 1, true, 0.f) && refuses(6, 1, false, 0.f) && refuses(6, 1, false, 0.1f) && refuses(3, 0, false, NOT_A_NUMBER) && refuses(3, 1, false, 40.f) && refuses(3, 2, false, NOT_A_NUMBER));
   Constants infinite = find(32264).constants;
   infinite.taa[6][3] = infinite.taa[6][2];
   const std::optional<Frame> endless = MakeFrame(infinite, true, true);
   Report("a projection without an end", endless && std::isfinite(endless->inputs[16]) && endless->inputs[16] > 1e30f);
}

// ---- Who draws ----

void CheckVariants()
{
   const auto all = [](const auto& shaders, Variant variant) { return std::ranges::all_of(shaders, [&](uint32_t shader) { return GetVariant(shader) == variant; }); };
   Report("each shader's motion is its class's", all(Valhalla::TAA_PS, Variant::MotionVectors) && all(Valhalla::TAA_CAMERA_MOTION_PS, Variant::CameraMotion) && all(Valhalla::TAA_SKY_PS, Variant::Sky));
   Report("only the shaders with motion vectors read t1", ReadsMotionVectors(Variant::MotionVectors) && !ReadsMotionVectors(Variant::CameraMotion) && !ReadsMotionVectors(Variant::Sky));
   const auto motion_is = [](std::optional<Luma::Math::uint2> size, bool has_vectors, bool is_placeholder) {
      const MotionInput motion = GetMotionInput(size, {3840, 2160});
      return motion.has_vectors == has_vectors && motion.is_placeholder == is_placeholder;
   };
   Report("motion vectors of the color's size", motion_is({{3840, 2160}}, true, false));
   Report("a smaller texture is the placeholder", motion_is({{4, 4}}, false, true));
   Report("no texture is no placeholder", motion_is(std::nullopt, false, false));
}

void CheckRefusals(const Constants& constants)
{
   const Bindings good = {.has_upscaler = true, .is_direct_list = true, .has_constants = true, .output_size = {3840, 2160}, .has_color = true, .has_motion = true, .has_depth = true, .has_targets = {true, true, true}};
   const auto with = [&](auto change) {
      Bindings bindings = good;
      change(bindings);
      return Check(bindings, constants);
   };
   Report("a complete draw is taken", Check(good, constants) == Refusal::None);
   Report("no upscaler", with([](Bindings& bindings) { bindings.has_upscaler = false; }) == Refusal::NoUpscaler);
   Report("another kind of list", with([](Bindings& bindings) { bindings.is_direct_list = false; }) == Refusal::NotDirectList);
   Report("unreadable constants", with([](Bindings& bindings) { bindings.has_constants = false; }) == Refusal::NoConstants);
   Report("no color, motion vectors or depth", with([](Bindings& bindings) { bindings.has_color = false; }) == Refusal::NoInput && with([](Bindings& bindings) { bindings.has_motion = false; }) == Refusal::NoInput && with([](Bindings& bindings) { bindings.has_depth = false; }) == Refusal::NoInput);
   Report("the shaders without motion vectors don't need any, but the rest", with([](Bindings& bindings) { bindings.variant = Variant::CameraMotion; bindings.has_motion = false; }) == Refusal::None && with([](Bindings& bindings) { bindings.variant = Variant::CameraMotion; bindings.has_depth = false; }) == Refusal::NoInput);
   Report("the sky as the first draw", with([](Bindings& bindings) { bindings.variant = Variant::Sky; }) == Refusal::SkyFirst);
   bool targets = true;
   for (size_t i = 0; i < 3; i++)
      targets &= with([&](Bindings& bindings) { bindings.has_targets[i] = false; }) == Refusal::NoTarget;
   Report("each missing target", targets);
   Report("an output of another size", with([](Bindings& bindings) { bindings.output_size = {3840, 2159}; }) == Refusal::Upscaled && with([](Bindings& bindings) { bindings.output_size = {2560, 2160}; }) == Refusal::Upscaled);
   Constants scaled = constants;
   scaled.taa[2] = {3200.f, 1800.f, 1.f / 3200.f, 1.f / 1800.f};
   Report("below 100%", Check(good, scaled) == Refusal::Upscaled);
   Report("PQ or sRGB", IsPq(false, true, true) && IsPq(false, false, true) && !IsPq(true, false, true) && !IsPq(false, true, false) && IsPq(false, true, std::nullopt) && !IsPq(false, false, std::nullopt) && !IsPq(true, false, std::nullopt));
}

const int LIST_A = 0, LIST_B = 0, OUTPUT_A = 0, OUTPUT_B = 0; // Their addresses

Key MakeKey(float seed, uint64_t present, const void* list = &LIST_A, const void* output = &OUTPUT_A)
{
   return {.list = list, .output = output, .jitter_and_seed = {0.125f, -0.25f, seed}, .present = present};
}

Frame MakeCounted(uint32_t counter)
{
   Frame frame;
   frame.counter = counter;
   return frame;
}

void CheckLatch()
{
   {
      // The normal, sky and dithered shaders, or the normal one twice: the hash isn't in the key
      Latch latch;
      bool passed = latch.Ask(MakeKey(1.f, 1)) == Answer::Decide && !latch.IsDrawn();
      latch.Finish(MakeCounted(1), true);
      passed &= latch.IsDrawn() && latch.Ask(MakeKey(1.f, 1)) == Answer::Skip && latch.Ask(MakeKey(1.f, 1)) == Answer::Skip;
      Report("three draws: one is Luma's, two are skipped", passed);
      Report("the next frame is decided again", latch.Ask(MakeKey(2.f, 2)) == Answer::Decide && !latch.IsDrawn());
   }
   {
      Latch latch;
      const bool passed = latch.Ask(MakeKey(1.f, 1)) == Answer::Decide && latch.Ask(MakeKey(1.f, 1)) == Answer::Leave && latch.Ask(MakeKey(1.f, 1)) == Answer::Leave;
      Report("a refused first draw leaves the others to the game", passed && latch.Ask(MakeKey(2.f, 1)) == Answer::Decide);
   }
   {
      Latch latch;
      latch.Ask(MakeKey(1.f, 1));
      latch.Finish(MakeCounted(1), true);
      Report("another output in the frame is the game's", latch.Ask(MakeKey(1.f, 1, &LIST_A, &OUTPUT_B)) == Answer::OtherOutput && latch.Ask(MakeKey(1.f, 1)) == Answer::Skip);
      Report("so is another list", latch.Ask(MakeKey(1.f, 1, &LIST_B)) == Answer::OtherList && latch.Ask(MakeKey(1.f, 1)) == Answer::Skip);
      Report("a present between two draws of a frame", latch.Ask(MakeKey(1.f, 2)) == Answer::Skip);
      Report("the same constants long after are another frame", latch.Ask(MakeKey(1.f, 3)) == Answer::Decide);
   }
}

// ---- Starting over ----

void CheckReset()
{
   // The frame `counter`, after Luma drew 10 in PQ and `between` happened
   const auto resets = [](uint32_t counter, auto between, bool is_placeholder = false, bool is_pq = true, bool has_new_textures = false, bool has_new_history = false) {
      Latch latch;
      latch.Ask(MakeKey(1.f, 1));
      latch.Finish(MakeCounted(10), true);
      between(latch);
      latch.Ask(MakeKey(2.f, 2));
      Frame frame = MakeCounted(counter);
      frame.has_new_history = has_new_history;
      return NeedsReset(latch, frame, is_placeholder, is_pq, has_new_textures);
   };
   const auto nothing = [](Latch&) {};
   Report("the next frame goes on", !resets(11, nothing));
   Report("also when the game's counter stands still", !resets(10, nothing));
   Report("a frame without a TAA in between", resets(12, nothing) && resets(9, nothing));
   Report("the placeholder", resets(11, nothing, true));
   Report("HDR turned off", resets(11, nothing, false, false));
   Report("a new texture", resets(11, nothing, false, true, true));
   Report("the game's own reset", resets(11, nothing, false, true, false, true));
   Report("the last frame shown again, or a resolve that isn't Luma's", resets(11, [](Latch& latch) { latch.Interrupt(); }));
   Report("a frame that the game drew", resets(11, [](Latch& latch) { latch.Ask(MakeKey(1.5f, 1)); }));
   Latch first;
   first.Ask(MakeKey(1.f, 1));
   Report("the first frame", NeedsReset(first, MakeCounted(0), false, true, false));
   first.Interrupt();
   first.Ask(MakeKey(2.f, 2));
   first.Finish(MakeCounted(11), true);
   first.Ask(MakeKey(3.f, 3));
   Report("once only", !NeedsReset(first, MakeCounted(12), false, true, false));
   Latch wrapped;
   wrapped.Ask(MakeKey(1.f, 1));
   wrapped.Finish(MakeCounted(UINT32_MAX), true);
   wrapped.Ask(MakeKey(2.f, 2));
   Report("the counter starts again from 0", !NeedsReset(wrapped, MakeCounted(0), false, true, false));
}

void CheckHistoryFlag(Constants constants)
{
   constants.taa[4][3] = 1.f;
   const std::optional<Frame> one = MakeFrame(constants, true, true);
   constants.taa[5][0] = 1.f;
   const std::optional<Frame> both = MakeFrame(constants, true, true);
   Report("the game's reset takes both of its weights", one && both && !one->has_new_history && both->has_new_history);
}

void CheckDither()
{
   DitherStamp stamp;
   bool passed = stamp.Draw({&LIST_A, 1, 10}) && !stamp.Draw({&LIST_A, 1, 10}) && !stamp.Draw({&LIST_A, 1, {}});
   Report("the first blend clears, the others add to it", passed);
   Report("the TAA takes it once", stamp.Take({&LIST_A, 1, 10}) && !stamp.Take({&LIST_A, 1, 10}));
   Report("nothing drawn", !DitherStamp().Take({&LIST_A, 1, 10}));
   stamp.Draw({&LIST_A, 1, 10});
   Report("another list's", !stamp.Take({&LIST_B, 1, 10}));
   stamp.Draw({&LIST_A, 1, 10});
   Report("the last frame's on the same list", !stamp.Take({&LIST_A, 2, 11}));
   stamp.Draw({&LIST_A, 1, 10});
   Report("a blend of the next frame starts over", stamp.Draw({&LIST_A, 2, 11}));
   stamp.Draw({&LIST_A, 1, 20});
   Report("a present in between, with and without the counter", stamp.Take({&LIST_A, 2, 20}) && stamp.Draw({&LIST_A, 1, {}}) && stamp.Take({&LIST_A, 2, 20}));
   stamp.Draw({&LIST_A, 1, {}});
   Report("one from long ago", !stamp.Take({&LIST_A, 3, 10}));
   stamp.Draw({&LIST_A, 1, 10});
   stamp.Draw({&LIST_A, 1, {}});
   Report("the counter stays known after a blend without it", !stamp.Take({&LIST_A, 2, 11}));
}
} // namespace

int main(int argc, char** argv)
{
   std::vector<Record> records;
   std::ifstream file(argc > 1 ? argv[1] : "", std::ios::binary);
   for (Record record; file.read(reinterpret_cast<char*>(&record), sizeof(record));)
      records.push_back(record);
   Report("captured frames, all with their constants", records.size() > 20 && std::ranges::all_of(records, [](const Record& record) { return record.has_taa && record.has_view; }), std::format("{}", records.size()));
   if (failures)
      return failures;
   CheckMotion(records);
   CheckNearMotion(records);
   CheckConstants(records);
   bool counted = true;
   for (size_t i = 1; i < records.size(); i++)
      counted &= records[i].index != records[i - 1].index + 1 || GetCounter(records[i].constants) == GetCounter(records[i - 1].constants) + 1;
   Report("the game counts its frames, also over scene switches", counted);
   CheckVariants();
   CheckRefusals(records.front().constants);
   CheckLatch();
   CheckReset();
   CheckHistoryFlag(records.front().constants);
   CheckDither();
   return failures;
}
