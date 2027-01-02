#include "Effects/SuperResolution/LumaTaa.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

#include "Effects/SuperResolution/SuperResolutionKeys.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/Shaders.hpp"
#include "Utils/Hash.hpp"

namespace Luma::Effects::SR::LumaTaa {
namespace {
constexpr uint32_t FLAG_RESET = 1u << 0;
constexpr uint32_t FLAG_INVERTED_DEPTH = 1u << 1;
constexpr uint32_t FLAG_REACTIVE_MASK = 1u << 2;
constexpr uint32_t FLAG_RESURRECTION = 1u << 3;
constexpr uint32_t FLAG_MOVING_EDGE = 1u << 4;
constexpr uint32_t FLAG_REPEAT_CHECK = 1u << 5;
constexpr uint32_t FLAG_HIGHLIGHT_LIMIT = 1u << 6;

constexpr std::array<uint64_t, QUALITY_COUNT> NATIVE_SHADERS = {"LumaTAA_Low"_h, "LumaTAA_Medium"_h, "LumaTAA_High"_h};
constexpr std::array<uint64_t, QUALITY_COUNT> UPSCALE_SHADERS = {"LumaTAA_LowUpscale"_h, "LumaTAA_MediumUpscale"_h, "LumaTAA_HighUpscale"_h};
// "TAA_RENDER_SUBRECT": the render resolution varies, in inputs that can be larger
constexpr std::array<uint64_t, QUALITY_COUNT> DYNAMIC_SHADERS = {"LumaTAA_LowDynamic"_h, "LumaTAA_MediumDynamic"_h, "LumaTAA_HighDynamic"_h};

bool IsDynamic(const SettingsData& settings)
{
   return settings.render_width != settings.max_render_width || settings.render_height != settings.max_render_height;
}

// A dynamic resolution upscales even at the output's: the native resolves keep other textures
bool IsUpscaling(const SettingsData& settings)
{
   return IsDynamic(settings) || settings.render_width != settings.output_width || settings.render_height != settings.output_height;
}

// Whether the jitter equals the one a period ago
bool RecordJitter(History& history, const DrawParams& params)
{
   constexpr float TOLERANCE = 0.01f; // Pixels
   Math::float2& period_jitter = history.period_jitters[history.frame_index % JITTER_PHASES];
   const bool repeated = std::abs(period_jitter.x - params.jitter_x) <= TOLERANCE && std::abs(period_jitter.y - params.jitter_y) <= TOLERANCE;
   period_jitter = {params.jitter_x, params.jitter_y};
   return repeated;
}
} // namespace

void RegisterShaders()
{
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr std::string_view FILE = "Core/Luma_TAA.hlsl";
   static constexpr Define LOW[] = {{"TAA_QUALITY", "0"}};
   static constexpr Define MEDIUM[] = {{"TAA_QUALITY", "1"}};
   static constexpr Define HIGH[] = {{"TAA_QUALITY", "2"}};
   static constexpr Define LOW_UPSCALE[] = {{"TAA_QUALITY", "0"}, {"TAA_UPSCALE", "1"}};
   static constexpr Define MEDIUM_UPSCALE[] = {{"TAA_QUALITY", "1"}, {"TAA_UPSCALE", "1"}};
   static constexpr Define HIGH_UPSCALE[] = {{"TAA_QUALITY", "2"}, {"TAA_UPSCALE", "1"}};
   static constexpr Define LOW_DYNAMIC[] = {{"TAA_QUALITY", "0"}, {"TAA_UPSCALE", "1"}, {"TAA_RENDER_SUBRECT", "1"}};
   static constexpr Define MEDIUM_DYNAMIC[] = {{"TAA_QUALITY", "1"}, {"TAA_UPSCALE", "1"}, {"TAA_RENDER_SUBRECT", "1"}};
   static constexpr Define HIGH_DYNAMIC[] = {{"TAA_QUALITY", "2"}, {"TAA_UPSCALE", "1"}, {"TAA_RENDER_SUBRECT", "1"}};
   constexpr Shaders::Files::CustomShader SHADERS[] = {
      {.name = "LumaTAA_Low", .file = FILE, .target = "cs_5_0", .defines = LOW},
      {.name = "LumaTAA_Medium", .file = FILE, .target = "cs_5_0", .defines = MEDIUM},
      {.name = "LumaTAA_High", .file = FILE, .target = "cs_5_0", .defines = HIGH},
      {.name = "LumaTAA_LowUpscale", .file = FILE, .target = "cs_5_0", .defines = LOW_UPSCALE},
      {.name = "LumaTAA_MediumUpscale", .file = FILE, .target = "cs_5_0", .defines = MEDIUM_UPSCALE},
      {.name = "LumaTAA_HighUpscale", .file = FILE, .target = "cs_5_0", .defines = HIGH_UPSCALE},
      {.name = "LumaTAA_LowDynamic", .file = FILE, .target = "cs_5_0", .defines = LOW_DYNAMIC},
      {.name = "LumaTAA_MediumDynamic", .file = FILE, .target = "cs_5_0", .defines = MEDIUM_DYNAMIC},
      {.name = "LumaTAA_HighDynamic", .file = FILE, .target = "cs_5_0", .defines = HIGH_DYNAMIC},
   };
   for (const Shaders::Files::CustomShader& shader : SHADERS)
      Shaders::Files::AddCustom(shader);
}

bool Supports(const SettingsData& settings)
{
   return std::max(settings.render_width, settings.max_render_width) <= settings.output_width &&
      std::max(settings.render_height, settings.max_render_height) <= settings.output_height;
}

bool Supports(const SettingsData& settings, const DrawParams& params)
{
   // Up to the output's: a game may round a range's sizes otherwise
   if (IsDynamic(settings))
      return params.render_width <= settings.output_width && params.render_height <= settings.output_height;
   return params.render_width == settings.render_width && params.render_height == settings.render_height;
}

bool SharesResources(const SettingsData& a, const SettingsData& b)
{
   if (!IsUpscaling(a) || !IsUpscaling(b))
      return a == b;
   SettingsData same = a;
   same.render_width = b.render_width;
   same.render_height = b.render_height;
   same.max_render_width = b.max_render_width;
   same.max_render_height = b.max_render_height;
   same.dynamic_resolution = b.dynamic_resolution;
   return same == b;
}

bool HasHistory2x(const SettingsData& settings)
{
   return settings.luma_taa_quality >= HISTORY_2X_QUALITY && !IsUpscaling(settings);
}

bool HasResurrection(const SettingsData& settings)
{
   return settings.luma_taa_quality >= MEDIUM_QUALITY && !IsUpscaling(settings);
}

bool HasRepeatCheck(const SettingsData& settings)
{
   return settings.luma_taa_quality >= MEDIUM_QUALITY && !IsUpscaling(settings);
}

uint64_t GetShaderHash(const SettingsData& settings)
{
   const auto& shaders = IsDynamic(settings) ? DYNAMIC_SHADERS : (IsUpscaling(settings) ? UPSCALE_SHADERS : NATIVE_SHADERS);
   return shaders[std::min(settings.luma_taa_quality, QUALITY_COUNT - 1)];
}

std::array<uint64_t, 3> GetShaderHashes(uint32_t quality)
{
   const uint32_t index = std::min(quality, QUALITY_COUNT - 1);
   return {NATIVE_SHADERS[index], UPSCALE_SHADERS[index], DYNAMIC_SHADERS[index]};
}

int ComputeJitterPhases(const SettingsData& settings)
{
   if (!IsUpscaling(settings))
      return int(JITTER_PHASES);
   // FSR's count, so every output pixel gets a sample within a cycle. That of the smallest render resolution of a range, as a count
   // that follows it would break the cycles.
   const float scale = float(settings.output_width) / float(settings.render_width);
   return std::max(int(JITTER_PHASES), int(float(JITTER_PHASES) * scale * scale));
}

Constants BeginDraw(History& history, const SettingsData& settings, const DrawParams& params, bool reactive_mask)
{
   bool resurrection = true;
   bool moving_edge = true;
   bool repeat_check = RecordJitter(history, params);
#if DEVELOPMENT
   resurrection = Settings::Get(Keys::SR_LUMA_TAA_RESURRECTION);
   moving_edge = Settings::Get(Keys::SR_LUMA_TAA_MOVING_EDGE);
   repeat_check &= Settings::Get(Keys::SR_LUMA_TAA_REPEAT_CHECK);
#endif
   uint32_t flags = 0;
   flags |= params.reset || !history.valid ? FLAG_RESET : 0u;
   flags |= settings.inverted_depth ? FLAG_INVERTED_DEPTH : 0u;
   flags |= reactive_mask ? FLAG_REACTIVE_MASK : 0u;
   flags |= resurrection ? FLAG_RESURRECTION : 0u;
   flags |= moving_edge ? FLAG_MOVING_EDGE : 0u;
   flags |= repeat_check ? FLAG_REPEAT_CHECK : 0u;
   flags |= Settings::Get(Keys::SR_LUMA_TAA_REDUCE_HIGHLIGHT_FLICKER) ? FLAG_HIGHLIGHT_LIMIT : 0u;
   const Math::float2 render = {float(params.render_width), float(params.render_height)};
   const Math::float2 output = {float(settings.output_width), float(settings.output_height)};
   // Games pass an infinite projection's far plane as they like (FLT_MAX), the shader multiplies both planes
   const float max_far_plane = params.near_plane * 1e6f;
   return {
      .render_resolution = render,
      .inv_render_resolution = {1.f / render.x, 1.f / render.y},
      .motion_vector_scale = params.mvs_scale,
      .depth_near_far = {params.near_plane, params.near_plane > 0.f ? std::min(params.far_plane, max_far_plane) : params.far_plane},
      .flags = flags,
      // "DrawParams" jitter offsets the projection, so the pixel center samples the scene at minus that offset
      .jitter = {-params.jitter_x, -params.jitter_y},
      .frame_index = history.frame_index,
      .output_resolution = output,
      .inv_output_resolution = {1.f / output.x, 1.f / output.y},
   };
}

void FinishDraw(History& history)
{
   history.frame_index++;
   history.valid = true;
}
} // namespace Luma::Effects::SR::LumaTaa
