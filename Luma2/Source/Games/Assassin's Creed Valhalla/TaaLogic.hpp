#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

#include "Common/Math.hpp"
#include "TaaShaders.hpp"

// What Luma decides at the game's TAA from its constants, without D3D, so that "Tools/ValhallaLogicCheck" can run it
namespace Valhalla::TaaLogic {
using Luma::Math::uint2;
using Row = std::array<float, 4>;

// As the shaders read them, up to the last row Luma needs
struct Constants
{
   std::array<Row, 7> taa = {}; // `b0,space2`
   std::array<Row, 73> view = {}; // `b0,space1`
};

// ---- Whether Luma can draw ----

enum class Refusal : uint8_t
{
   None,
   NoUpscaler,
   NotDirectList,
   SkyFirst,
   NoConstants,
   Upscaled, // Below 100%, or an output of another size than the constants'
   NoInput,
   NoTarget,
   BadCamera,
   Failed, // A pass or the upscaler
   Count,
};

constexpr std::array<std::string_view, size_t(Refusal::Count)> REFUSAL_NAMES = {"none", "no upscaler", "not a direct command list", "the sky is drawn first", "the constants can't be read", "the input and output sizes differ", "an input is missing", "a target is missing", "the camera isn't usable", "a pass or the upscaler failed"};

// What a resolve of the game's takes the motion from
enum class Variant : uint8_t
{
   MotionVectors,
   CameraMotion, // Without motion vectors
   Sky, // Either: its tiles have the same shaders in both
};

// Of a resolve at 100%
constexpr Variant GetVariant(uint32_t pixel_shader)
{
   if (std::ranges::contains(TAA_SKY_PS, pixel_shader))
      return Variant::Sky;
   return std::ranges::contains(TAA_CAMERA_MOTION_PS, pixel_shader) ? Variant::CameraMotion : Variant::MotionVectors;
}

// Whether `t1` is this draw's. Otherwise it can be one from long ago.
constexpr bool ReadsMotionVectors(Variant variant)
{
   return variant == Variant::MotionVectors;
}

struct MotionInput
{
   bool has_vectors = false;
   bool is_placeholder = false; // 4x4 in place of the motion vectors, at a scene switch
};

// `motion_size`: of the texture in `t1`, none without one
constexpr MotionInput GetMotionInput(std::optional<uint2> motion_size, uint2 color_size)
{
   const bool has_vectors = motion_size == color_size;
   return {.has_vectors = has_vectors, .is_placeholder = motion_size && !has_vectors};
}

// What a draw of the TAA has bound
struct Bindings
{
   Variant variant = Variant::MotionVectors;
   bool has_upscaler = false;
   bool is_direct_list = false;
   bool has_constants = false;
   uint2 output_size;
   bool has_color = false;
   bool has_motion = false; // Also the 4x4 placeholder of a scene switch
   bool has_depth = false;
   std::array<bool, 3> has_targets = {};
};

inline Refusal Check(const Bindings& bindings, const Constants& constants)
{
   if (!bindings.has_upscaler)
      return Refusal::NoUpscaler;
   if (!bindings.is_direct_list)
      return Refusal::NotDirectList;
   // The sky's shaders don't tell whether the frame has motion vectors, and both guesses are wrong in the other case. The game has drawn other tiles first in
   // every capture, so nothing is lost by leaving it such a frame.
   if (bindings.variant == Variant::Sky)
      return Refusal::SkyFirst;
   if (!bindings.has_constants)
      return Refusal::NoConstants;
   if (!std::ranges::all_of(bindings.has_targets, [](bool has_target) { return has_target; }))
      return Refusal::NoTarget;
   const Row& output = constants.taa[1];
   const Row& input = constants.taa[2];
   if (output[0] != input[0] || output[1] != input[1] || output[0] != float(bindings.output_size.x) || output[1] != float(bindings.output_size.y))
      return Refusal::Upscaled;
   const bool has_motion = bindings.has_motion || bindings.variant == Variant::CameraMotion;
   if (!bindings.has_color || !has_motion || !bindings.has_depth)
      return Refusal::NoInput;
   return Refusal::None;
}

// ---- The camera and the passes' constants ----

// What the sky's depth can differ by from the same division on the GPU. In play the sky is at 32264, and nothing else comes near.
constexpr float FAR_MARGIN = 1.f / 1024.f;
// Above it an upscaler shows a moving thing without any history
constexpr float MAX_REACTIVE = 0.9f;

// The previous clip x, y and w, without the jitter, of a pixel at the far depth: each is a row's dot with (ndc x, ndc y, 1). As the sky pass (0xA197DFD1)
// does it: through the inverse projection to the view, to the world, then the previous view projection, which has the current jitter, so that it cancels out.
// The game divides by the view position's w in between, which scales all three and so changes nothing.
// The fourth of each row is for a nearer pixel, times 1 / its linear depth - 1 / the far one: how far the camera went. From its positions, as the matrices hold
// them less exactly: a still camera would move what is near it by pixels.
inline std::array<std::array<double, 4>, 3> GetPreviousClip(const Constants& constants)
{
   using Vector = std::array<double, 4>;
   const auto apply = [&](size_t row, const Vector& vector) {
      double sum = 0.0;
      for (size_t i = 0; i < vector.size(); i++)
         sum += double(constants.view[row][i]) * vector[i];
      return sum;
   };
   const std::array<Vector, 3> ndc = {{{1.0, 0.0, 0.0, 0.0}, {0.0, 1.0, 0.0, 0.0}, {0.0, 0.0, constants.view[54][1], 1.0}}};
   std::array<std::array<double, 4>, 3> rows = {};
   for (size_t column = 0; column < ndc.size(); column++)
   {
      const Vector view = {apply(69, ndc[column]), apply(70, ndc[column]), apply(71, ndc[column]), apply(72, ndc[column])};
      const Vector world = {apply(6, view), apply(7, view), apply(8, view), view[3]};
      rows[0][column] = apply(38, world);
      rows[1][column] = apply(39, world);
      rows[2][column] = apply(41, world);
   }
   Vector moved = {};
   for (size_t i = 0; i < 3; i++)
      moved[i] = double(constants.view[2][i]) - constants.view[3][i];
   rows[0][3] = apply(38, moved);
   rows[1][3] = apply(39, moved);
   rows[2][3] = apply(41, moved);
   return rows;
}

// The game's own, of its frames: an integer among the floats
inline uint32_t GetCounter(const Constants& constants)
{
   return std::bit_cast<uint32_t>(constants.view[0][0]);
}

struct Frame
{
   std::array<float, 24> inputs = {}; // `b0` of "ACV_UpscalerInputsPS"
   std::array<float, 4> encode = {}; // `b0` of "ACV_UpscalerEncodePS"
   std::array<float, 2> jitter = {}; // Pixels
   float vertical_fov = 0.f; // Radians
   float near_plane = 0.f;
   float far_plane = FLT_MAX; // Of an infinite projection, as the depth for the upscaler is
   uint32_t counter = 0;
   bool has_new_history = false; // The game's own reset, seen after a load only
};

// `has_motion`: false without motion vectors, or with the placeholder of a scene switch. None for a camera an upscaler can't use.
inline std::optional<Frame> MakeFrame(const Constants& constants, bool has_motion, bool is_pq)
{
   const auto& taa = constants.taa;
   Frame frame;
   const std::array<std::array<double, 4>, 3> previous_clip = GetPreviousClip(constants);
   for (size_t row = 0; row < previous_clip.size(); row++)
   {
      for (size_t column = 0; column < 4; column++)
         frame.inputs[row * 4 + column] = float(previous_clip[row][column]);
   }
   const float width = taa[1][0];
   const float height = taa[1][1];
   frame.inputs[12] = width;
   frame.inputs[13] = height;
   frame.inputs[14] = 1.f / width;
   frame.inputs[15] = 1.f / height;

   // The game's projection: linear depth = (c6.x - c6.y) / (c6.z - c6.w + device depth), 1 at the near plane and 0 at the far one. In floats, as the game's.
   const Row& projection = taa[6];
   const float scale = projection[0] - projection[1];
   const float offset = projection[3] - projection[2];
   frame.near_plane = scale / (1.f - offset);
   const float far_plane = offset == 0.f ? FLT_MAX : std::min(scale / -offset, FLT_MAX);
   frame.inputs[16] = far_plane * (1.f - FAR_MARGIN);
   frame.inputs[17] = frame.near_plane;
   frame.inputs[18] = 1.f / far_plane;
   frame.inputs[19] = has_motion ? 1.f : 0.f;
   frame.inputs[20] = is_pq ? 1.f : 0.f;
   frame.inputs[21] = MAX_REACTIVE;

   frame.encode = {is_pq ? 1.f : 0.f, taa[4][0], taa[3][2], 0.f};
   frame.jitter = {taa[3][0], taa[3][1]};
   frame.vertical_fov = 2.f * std::atan(std::abs(constants.view[70][1]));
   frame.counter = GetCounter(constants);
   frame.has_new_history = taa[4][3] == 1.f && taa[5][0] == 1.f;

   const bool is_finite = std::ranges::all_of(frame.inputs, [](float value) { return std::isfinite(value); }) && std::isfinite(frame.encode[1]) && std::isfinite(frame.encode[2]);
   const bool has_jitter = std::abs(frame.jitter[0]) <= 1.f && std::abs(frame.jitter[1]) <= 1.f;
   if (!is_finite || !has_jitter || !(frame.near_plane > 0.f) || !(far_plane > frame.near_plane) || !(frame.vertical_fov > 0.f))
      return std::nullopt;
   return frame;
}

// PQ or sRGB. The TAA's target alone doesn't tell: its float format is the HDR one, but SDR's isn't known. So the swapchain decides (`is_hdr`), except that
// 8 bits are never PQ. Before the first present only the format is known.
constexpr bool IsPq(bool is_8_bit_target, bool is_float_target, std::optional<bool> is_hdr)
{
   return !is_8_bit_target && is_hdr.value_or(is_float_target);
}

// ---- One answer per frame ----

// The TAA is several draws, each of its own tiles of the screen. Luma draws all of it at the first.
enum class Answer : uint8_t
{
   Decide, // The first draw of a frame: followed by Finish
   Skip, // Luma drew it
   Leave, // The game's, as the first one was
   OtherList, // The game's: the frame was decided on another list, whose order with this one isn't known
   OtherOutput, // The game's: there is one history
   Count,
};

// A frame, by the noise's seed next to the jitter, new in each. Presents only tell it from one long gone: the game can already record the next frame.
struct Key
{
   const void* list = nullptr;
   const void* output = nullptr;
   std::array<float, 3> jitter_and_seed = {};
   uint64_t present = 0;
};

// The caller locks
class Latch
{
public:
   Answer Ask(const Key& key)
   {
      if (!has_frame || current.jitter_and_seed != key.jitter_and_seed || key.present > current.present + 1)
      {
         has_frame = true;
         current = key;
         was_drawn = is_drawn && !is_interrupted;
         is_drawn = false;
         is_interrupted = false;
         return Answer::Decide;
      }
      if (current.output != key.output)
         return Answer::OtherOutput;
      if (current.list != key.list)
         return Answer::OtherList;
      return is_drawn ? Answer::Skip : Answer::Leave;
   }

   // Whether the upscaler's history is the frame before's. After Decide.
   bool Continues(const Frame& frame, bool is_pq) const
   {
      // The game counts all of its frames, also those that show no TAA of these. It may stand still, but not jump.
      return was_drawn && frame.counter - counter <= 1 && is_pq == history_is_pq;
   }

   void Finish(const Frame& frame, bool is_pq)
   {
      is_drawn = true;
      counter = frame.counter;
      history_is_pq = is_pq;
   }

   // The game resolved its TAA in another way, or showed the last frame again
   void Interrupt() { is_interrupted = true; }

   bool IsDrawn() const { return is_drawn; }

private:
   Key current;
   bool has_frame = false;
   bool is_drawn = false; // The current frame, by Luma
   bool was_drawn = false; // The one before it
   bool is_interrupted = false;
   bool history_is_pq = false;
   uint32_t counter = 0;
};

// Whether the upscaler starts over. No camera cuts: the game has no sign of them, and a guess would be wrong in play.
inline bool NeedsReset(const Latch& latch, const Frame& frame, bool is_placeholder, bool is_pq, bool has_new_textures)
{
   return is_placeholder || frame.has_new_history || has_new_textures || !latch.Continues(frame, is_pq);
}

// ---- Luma's copy of the dither blend ----

// Where a blend or the TAA is recorded. The blend 0x3F91ECEF has no view constants, so its frame's counter isn't known.
struct Moment
{
   const void* list = nullptr;
   uint64_t present = 0;
   std::optional<uint32_t> counter;
};

// The TAA may only read what was drawn for it: before it on its list, in its frame. The caller locks.
class DitherStamp
{
public:
   // At a blend: whether it's the first for the next TAA, so that the copy has to be cleared
   bool Draw(const Moment& moment)
   {
      const bool is_first = !IsFor(moment);
      const std::optional<uint32_t> counter = moment.counter || is_first ? moment.counter : last.counter;
      last = moment;
      last.counter = counter;
      return is_first;
   }

   // At the TAA, which ends it
   bool Take(const Moment& moment)
   {
      const bool is_for = IsFor(moment);
      last = {};
      return is_for;
   }

private:
   bool IsFor(const Moment& moment) const
   {
      if (!last.list || last.list != moment.list || (last.counter && moment.counter && last.counter != moment.counter))
         return false;
      return moment.present <= last.present + 1; // The present that ends the last frame can come in between
   }

   Moment last;
};
} // namespace Valhalla::TaaLogic
