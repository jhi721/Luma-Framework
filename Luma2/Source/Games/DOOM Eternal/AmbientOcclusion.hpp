#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "Common/Math.hpp"
#include "Draw/Draw.hpp"
#include "Effects/XeGTAO/Vulkan/VulkanXeGTAO.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Resources/Resources.hpp"

// XeGTAO or GT-VBAO in place of the game's directional occlusion ("computedirectionalocclusion" and its temporal pass), at half the scene's size. The game's units
// are meters.
//
// The game's module, in the order of a frame on the graphics queue:
// - The downsampled depth (0x10141B7F, AMD's 0xE107C3AA), every frame: copies the geometry's ids, AO_GEO_IDS, whose layout isn't known at the occlusion.
// - The velocity's fill (0xF5FCEACE, AMD's 0x1FEE4474), after the occlusion: keeps the velocity, AO_FILLED_VELOCITY. The engine has two images and takes them
//   by the parity of AoConstants::frame_number, so it is this one again two frames later, with the solid objects in it before the occlusion. Forgets it when
//   the game destroys it.
// - The occlusion, in place of its dispatch: DrawAmbientOcclusion() with what AO_* names, the copy and the velocity of the same parity in the layout that it
//   has on this command buffer. Where it says why not, the game's own draws.
// - The temporal pass (0x39ADDD18), in place of its dispatch: DrawTemporalOcclusion(). Where it's false, the game's own draws.
// - AoState::Drop() in a frame with the setting off.
// AoState is for one thread at a time. Options::xegtao on, AO_TEXTURES and AO_SHADERS registered.
namespace DoomEternal {
using Luma::Math::float2;
using Luma::Math::float4;
using Luma::Math::uint2;
namespace XeGTAO = Luma::Effects::XeGTAO;

struct AoBinding
{
   uint32_t set = 0;
   uint32_t binding = 0;
};

// Of the game's passes
inline constexpr AoBinding AO_GEO_IDS = {1, 1}, AO_FILLED_VELOCITY = {1, 1};
inline constexpr AoBinding AO_CONSTANTS = {0, 0}, AO_HALF_DEPTH = {0, 2}, AO_OUTPUT = {1, 2}; // The occlusion's
inline constexpr AoBinding AO_TEMPORAL_OUTPUT = {1, 3};

// The start of the occlusion's constants, AO_CONSTANTS
struct AoConstants
{
   float4 projection_matrix_z; // Of a depth with near 0 and far 1
   float4 projection_matrix_y;
   float4 render_view_size;
   float4 ssdo_parms_2; // z: where it ends
   std::array<float4, 2> packed_inverse_projection; // UV and the same depth to view space, without the jitter
   float4 frame_number;
   std::array<float4, 3> inverse_view_matrix; // Rows, w: the view's origin
   float weapon_depth_end; // Of the same depth: what is nearer is the weapon, whose depth is squeezed by the bias
   float weapon_depth_bias;
};

static_assert(offsetof(AoConstants, ssdo_parms_2) == 48 && offsetof(AoConstants, packed_inverse_projection) == 64 && offsetof(AoConstants, inverse_view_matrix) == 112);
static_assert(offsetof(AoConstants, weapon_depth_end) == 160 && sizeof(AoConstants) == 168);

// "Luma_DoomEternal_AO.hlsl"'s constant buffer
struct AoInputs
{
   std::array<float4, 3> view_to_world;
   float4 uv_to_view;
   float2 depth_projection;
   uint2 size;
   uint2 scene_size;
   float2 velocity_scale; // 0: no velocity
   float gun_min_depth = 1.f;
   float gun_scale = 1.f;
   float max_distance = 0.f;
   float padding = 0.f;
};

static_assert(offsetof(AoInputs, uv_to_view) == 48 && offsetof(AoInputs, depth_projection) == 64 && offsetof(AoInputs, scene_size) == 80 && offsetof(AoInputs, gun_min_depth) == 96 && sizeof(AoInputs) == 7 * 16);

enum class AmbientOcclusion : int32_t
{
   Vanilla,
   XeGTAO,
   GTVBAO,
   Count,
};

// Why the game's occlusion drew
enum class AoFallback : uint8_t
{
   None,
   Constants,
   Images,
   Layouts,
   Sizes,
   Projection,
   Distance,
   Shaders,
   Textures,
   Failed,
   Count,
};

inline constexpr auto AO_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "the constant buffer", "the depth, the geometry's ids or the target", "an image whose layout isn't known", "the images' sizes", "the projection", "the distance", "Luma's shaders, which aren't compiled yet", "a texture", "a pass that didn't run"});
static_assert(AO_FALLBACK_NAMES.size() == size_t(AoFallback::Count));

inline constexpr std::array<std::string_view, 4> AO_TEXTURES = {"doom_eternal_ao_depth", "doom_eternal_ao_normals", "doom_eternal_ao_motion", "doom_eternal_ao"};

// "Luma_DoomEternal_AO.hlsl"'s: name, entry
inline constexpr std::array<std::pair<std::string_view, std::string_view>, 2> AO_SHADERS = {{{"DoomEternal_AOInputs", "inputs_cs"}, {"DoomEternal_AOEncode", "encode_cs"}}};

struct AoTuning
{
   float radius = 1.f; // Meters
   float gun_radius = 1.f; // The same for the first person gun
   float power = 1.f; // Of what the game's shaders multiply with
   float thickness = 1.f; // GT-VBAO's, of its radius
};

// Fitted offline to the game's medium quality at 4 m (EternalAoCheck's Fit.py), then raised to 6 m in the game against its high quality: in a room 0.94 to 1.03 of
// its darkening at 3 to 12 m, with 4 m 0.79 to 0.82. Nearer than 3 m the radius changes nothing, and with 12 m the walls get too dark. The gun's radius
// isn't fitted. Its projection is narrower than the scene's: it's about 1.8 times as wide here as it is deep.
// GT-VBAO is fitted offline to be as dark as that XeGTAO, with a thickness of 0.2. That was too dark on grass in the game, and 0.1 too light in rooms.
constexpr AoTuning XEGTAO_TUNING = {.radius = 6.f, .gun_radius = 1.f, .power = 1.1f};
constexpr AoTuning GTVBAO_TUNING = {.radius = 3.f, .gun_radius = 1.f, .power = 0.6f, .thickness = 0.15f};
constexpr float AO_FALLOFF = 0.9f; // XeGTAO's: the share of the radius over which an occluder fades out
constexpr XeGTAO::Quality AO_QUALITY = XeGTAO::Quality::Medium;
constexpr uint32_t AO_DENOISE_PASSES = 1;
constexpr uint64_t AO_RETRY_FRAMES = 60;
constexpr uint64_t AO_MAX_FRAME_GAP = 2; // Presents between two frames in a row, as the game may record a frame before the last one's present

// Whether an image is half of the scene's size, rounded either way
constexpr bool IsHalfSize(uint2 half, uint2 size)
{
   const auto is_half = [](uint32_t a, uint32_t b) { return a == b / 2 || a == (b + 1) / 2; };
   return is_half(half.x, size.x) && is_half(half.y, size.y);
}

struct AoImage
{
   uint2 size; // 0: there is none
   bool is_plain = true; // 2D, with a single sample
   bool has_layout = true; // A known one
};

// `geo_ids`: of the scene's size, which they tell
constexpr AoFallback CheckAoImages(const AoImage& half_depth, const AoImage& geo_ids, const AoImage& output)
{
   for (const AoImage& image : {half_depth, geo_ids, output})
   {
      if (image.size.x == 0 || image.size.y == 0 || !image.is_plain)
         return AoFallback::Images;
   }
   if (!half_depth.has_layout || !geo_ids.has_layout || !output.has_layout)
      return AoFallback::Layouts;
   return half_depth.size == output.size && IsHalfSize(output.size, geo_ids.size) ? AoFallback::None : AoFallback::Sizes;
}

// If not, the history follows the camera alone
constexpr bool IsUsableVelocity(const AoImage& velocity, uint2 scene_size)
{
   return velocity.size.x != 0 && velocity.size == scene_size && velocity.is_plain && velocity.has_layout;
}

struct AoView
{
   AoInputs inputs;
   XeGTAO::Params params; // Without the noise
};

// `size`: the occlusion's. `scale`: of the method's own tuning. An error says what makes no sense, the game's occlusion draws then.
inline std::expected<AoView, AoFallback> FindAoView(const AoConstants& constants, uint2 size, uint2 scene_size, bool has_velocity, AmbientOcclusion method, const AoTuning& scale = {})
{
   const bool is_gtvbao = method == AmbientOcclusion::GTVBAO;
   const AoTuning& tuning = is_gtvbao ? GTVBAO_TUNING : XEGTAO_TUNING;
   const auto& [first, second] = constants.packed_inverse_projection;
   const float4& z_row = constants.projection_matrix_z;
   const float near_plane = z_row.w / z_row.z;
   if (!(z_row.w < 0.f && z_row.z <= -1.f && near_plane > 0.f && second.z < 0.f && first.x > 0.f && first.y < 0.f && std::isfinite(near_plane) && std::isfinite(first.x / second.z) && std::isfinite(first.y / second.z) && std::isfinite(first.z) && std::isfinite(first.w)))
      return std::unexpected(AoFallback::Projection);
   if (!(constants.ssdo_parms_2.z > 0.f))
      return std::unexpected(AoFallback::Distance);
   // An odd size's last pixels are half outside, or missing
   const float2 covered = {float(size.x * 2) / float(scene_size.x), float(size.y * 2) / float(scene_size.y)};
   AoView view = {
      .inputs = {.view_to_world = constants.inverse_view_matrix,
         .uv_to_view = {first.x / -second.z * covered.x, first.y / -second.z * covered.y, first.z / -second.z, first.w / -second.z},
         .depth_projection = {-z_row.w, -1.f - z_row.z}, // For the depth as the game stores it, with near 1
         .size = size,
         .scene_size = scene_size,
         .max_distance = constants.ssdo_parms_2.z},
      .params = {.width = size.x,
         .height = size.y,
         .depth_unpack = XeGTAO::DepthUnpack::Linear,
         .effect_radius = tuning.radius * scale.radius,
         .radius_multiplier = 1.f,
         .falloff_range = AO_FALLOFF,
         .final_value_power = tuning.power * scale.power,
         .gtvbao_thickness = tuning.thickness * scale.thickness,
         .quality = AO_QUALITY,
         .mode = is_gtvbao ? XeGTAO::Mode::GTVBAO : XeGTAO::Mode::XeGTAO,
         .denoise_passes = AO_DENOISE_PASSES}};
   view.params.ndc_to_view_mul = {view.inputs.uv_to_view.x, view.inputs.uv_to_view.y};
   view.params.ndc_to_view_add = {view.inputs.uv_to_view.z, view.inputs.uv_to_view.w};
   if (has_velocity)
      view.inputs.velocity_scale = {1.f / covered.x, 1.f / covered.y};

   // The gun's depths, without their bias, are as near as the world's. All of them go in front of the near plane.
   const float gun_end = constants.weapon_depth_end + constants.weapon_depth_bias;
   const float gun_length = z_row.w / (gun_end + z_row.z);
   if (constants.weapon_depth_end > 0.f && gun_end < 1.f && gun_length > 0.f)
   {
      view.inputs.gun_min_depth = 1.f - gun_end;
      view.inputs.gun_scale = near_plane * 0.9f / gun_length;
      view.params.near_radius_depth = near_plane * 0.95f;
      view.params.near_radius = tuning.gun_radius * scale.gun_radius * view.inputs.gun_scale;
   }
   return view;
}

// What the occlusion's history is of
struct AoFrame
{
   std::array<float4, 3> inverse_view_matrix;
   std::array<float, 2> ndc_to_view_mul; // Params'
   uint2 size; // Params'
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
      if (last && last->method == frame.method && frame.index - last->index <= AO_MAX_FRAME_GAP && !IsCut(*last, frame))
         temporal = {.view_to_previous = GetViewToPrevious(*last, frame), .previous_ndc_to_view_mul = last->ndc_to_view_mul, .previous_size = {last->size.x, last->size.y}};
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

// Leaves the game's occlusion alone for AO_RETRY_FRAMES once Luma's couldn't be drawn, so the two don't take turns
class AoRetry
{
public:
   void Fail(AoFallback why, uint64_t frame)
   {
      reason = why;
      failed_frame = frame;
   }

   void Drop() { reason = AoFallback::None; }

   // The last failure while the game's is left alone
   AoFallback GetReason(uint64_t frame) const { return frame - failed_frame < AO_RETRY_FRAMES ? reason : AoFallback::None; }

private:
   AoFallback reason = AoFallback::None;
   uint64_t failed_frame = 0;
};

// ---- On the game's command buffer ----

struct AoState
{
   // What the temporal pass shows again
   struct Drawn
   {
      VkCommandBuffer command_buffer = VK_NULL_HANDLE;
      AoInputs inputs;
   };

   AoHistory history;
   AoRetry retry;
   std::optional<Drawn> drawn;
   bool has_velocity = false; // For the dev values, of the last one that was drawn
   bool has_restarted = false;

   void Drop()
   {
      history.Drop();
      retry.Drop();
      drawn.reset();
   }
};

struct AoImages
{
   Luma::Draw::Vulkan::Image half_depth; // AO_HALF_DEPTH
   Luma::Draw::Vulkan::Image geo_ids; // AO_GEO_IDS
   Luma::Draw::Vulkan::Image velocity; // Optional
   Luma::Draw::Vulkan::Image output; // AO_OUTPUT
};

inline AoImage DescribeAoImage(const Luma::Draw::Vulkan::Image& image)
{
   const VkExtent3D size = image ? image.GetSize() : VkExtent3D{};
   return {.size = {size.width, size.height}, .is_plain = image.type == VK_IMAGE_TYPE_2D && image.samples == VK_SAMPLE_COUNT_1_BIT, .has_layout = image.layout != VK_IMAGE_LAYOUT_UNDEFINED};
}

// Whether all the passes can be recorded, Core's too
inline bool HasAoShaders(VkDevice device, const XeGTAO::Params& params)
{
   const auto has = [device](uint64_t name) { return name == 0 || Luma::Resources::Database::HasShader(device, name); };
   return XeGTAO::IsEnabled() && std::ranges::all_of(AO_SHADERS, [&](const auto& shader) { return has(Luma::Utils::Hash::Name(shader.first)); }) && std::ranges::all_of(XeGTAO::ShadersFor(params, true), has) && has(Luma::Utils::Hash::Name("XeGTAO_Temporal"));
}

inline std::array<uint32_t, 3> GetAoGroups(uint2 size)
{
   return {(size.x + 7) / 8, (size.y + 7) / 8, 1};
}

// The last occlusion as the game's shaders read it
inline bool EncodeOcclusion(VkCommandBuffer command_buffer, VkDevice device, const AoInputs& inputs, const Luma::Draw::Vulkan::Image& output)
{
   namespace DB = Luma::Resources::Database;
   const auto occlusion = DB::FindTexture(device, Luma::Utils::Hash::Name("doom_eternal_ao")), normals = DB::FindTexture(device, Luma::Utils::Hash::Name("doom_eternal_ao_normals"));
   if (!occlusion || !normals)
      return false;
   const std::array<Luma::Draw::Vulkan::Image, 2> sources = {*occlusion, *normals};
   return Luma::Draw::Vulkan::DispatchCompute(command_buffer, {.shader = Luma::Utils::Hash::Name("DoomEternal_AOEncode"), .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&inputs, 1))}, .outputs = {output}, .groups = GetAoGroups(inputs.size)});
}

inline AoFallback TryDrawAmbientOcclusion(VkCommandBuffer command_buffer, VkDevice device, const AoConstants* constants, const AoImages& images, uint64_t frame, AmbientOcclusion method, const AoTuning& scale, AoState* state)
{
   namespace DB = Luma::Resources::Database;
   if (!constants)
      return AoFallback::Constants;
   const AoImage output = DescribeAoImage(images.output), geo_ids = DescribeAoImage(images.geo_ids);
   if (const AoFallback reason = CheckAoImages(DescribeAoImage(images.half_depth), geo_ids, output); reason != AoFallback::None)
      return reason;
   const bool has_velocity = IsUsableVelocity(DescribeAoImage(images.velocity), geo_ids.size);
   auto view = FindAoView(*constants, output.size, geo_ids.size, has_velocity, method, scale);
   if (!view)
      return view.error();
   if (!XeGTAO::Valid(view->params))
      return AoFallback::Sizes;
   if (!HasAoShaders(device, view->params))
      return AoFallback::Shaders;
   const auto get = [&](std::string_view name, VkFormat format) { return DB::GetTexture(device, Luma::Utils::Hash::Name(name), output.size.x, output.size.y, format, VK_IMAGE_USAGE_STORAGE_BIT); };
   const auto depth = get("doom_eternal_ao_depth", VK_FORMAT_R32_SFLOAT), normals = get("doom_eternal_ao_normals", VK_FORMAT_R16G16B16A16_SFLOAT);
   const auto motion = get("doom_eternal_ao_motion", VK_FORMAT_R16G16_SFLOAT), occlusion = get("doom_eternal_ao", VK_FORMAT_R16_SFLOAT);
   if (!depth || !normals || !motion || !occlusion)
      return AoFallback::Textures;

   const XeGTAO::Temporal temporal = state->history.Advance({.inverse_view_matrix = constants->inverse_view_matrix, .ndc_to_view_mul = view->params.ndc_to_view_mul, .size = output.size, .method = method, .index = frame});
   view->params.noise_index = state->history.GetNoiseIndex();
   state->has_velocity = has_velocity;
   state->has_restarted = temporal.reset;
   const std::array<Luma::Draw::Vulkan::Image, 3> sources = {images.half_depth, images.geo_ids, has_velocity ? images.velocity : Luma::Draw::Vulkan::Image()};
   // The first pass is the only one with images of the game's that Core could still refuse: nothing is recorded then
   const bool drew = Luma::Draw::Vulkan::DispatchCompute(command_buffer, {.shader = Luma::Utils::Hash::Name("DoomEternal_AOInputs"), .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&view->inputs, 1))}, .outputs = {*depth, *normals, *motion}, .groups = GetAoGroups(output.size)}) &&
      XeGTAO::Vulkan::Draw(command_buffer, *depth, *occlusion, view->params, *normals, &temporal, *motion) && EncodeOcclusion(command_buffer, device, view->inputs, images.output);
   if (!drew)
      return AoFallback::Failed;
   state->drawn = AoState::Drawn{.command_buffer = command_buffer, .inputs = view->inputs};
   return AoFallback::None;
}

// In place of the game's occlusion. `constants`: null if they can't be read. `frame`: the present's index. `method`: not Vanilla.
// `scale`: of its tuning. Anything but None: the
// game's own has to draw, and does so for the next AO_RETRY_FRAMES too.
inline AoFallback DrawAmbientOcclusion(VkCommandBuffer command_buffer, VkDevice device, const AoConstants* constants, const AoImages& images, uint64_t frame, AmbientOcclusion method, AoState* state, const AoTuning& scale = {})
{
   state->drawn.reset();
   if (const AoFallback reason = state->retry.GetReason(frame); reason != AoFallback::None)
      return reason;
   const AoFallback reason = TryDrawAmbientOcclusion(command_buffer, device, constants, images, frame, method, scale, state);
   if (reason != AoFallback::None)
   {
      state->history.Drop();
      state->retry.Fail(reason, frame);
   }
   return reason;
}

// In place of the game's temporal pass, whose output most shaders read: the same once more. `output`: AO_TEMPORAL_OUTPUT. False if DrawAmbientOcclusion()
// didn't draw right before it, or it can't: the game's own has to draw.
inline bool DrawTemporalOcclusion(VkCommandBuffer command_buffer, VkDevice device, const Luma::Draw::Vulkan::Image& output, AoState* state)
{
   const std::optional<AoState::Drawn> drawn = std::exchange(state->drawn, std::nullopt);
   const AoImage image = DescribeAoImage(output);
   return drawn && drawn->command_buffer == command_buffer && image.size == drawn->inputs.size && image.is_plain && image.has_layout && EncodeOcclusion(command_buffer, device, drawn->inputs, output);
}
} // namespace DoomEternal
