#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"
#include "Utils/Hash.hpp"
#include <cmath>

namespace Luma::Effects::XeGTAO {
namespace {
bool enabled = false;
}

void SetEnabled(bool value) { enabled = value; }

bool IsEnabled() { return enabled; }

void RegisterResources()
{
   if (!enabled) return;
   using namespace Resources::Database;
   Register({.name_hash = "xegtao_lut"_h, .name = "xegtao_lut", .kind = Kind::RuntimeTexture});
   // The last frame's, which another size can still be drawn from
   for (const std::string name : {"xegtao_history_even", "xegtao_history_odd"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::Idle});
   for (const std::string name : {"xegtao_depth", "xegtao_ao", "xegtao_ping"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange | Invalidation::Idle});
}

void RegisterShaders()
{
   if (!enabled) return;
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr std::string_view FILE = "Core/Luma_XeGTAO.hlsl";
   static constexpr Define INPUT_NORMALS[] = {{"INPUT_NORMALS", "1"}};
   static constexpr Define FINAL_APPLY[] = {{"XE_GTAO_FINAL_APPLY", "1"}};
   static constexpr Define TEMPORAL[] = {{"XE_GTAO_TEMPORAL", "1"}};
   constexpr Shaders::Files::CustomShader SHADERS[] = {
      {.name = "XeGTAO_Prefilter", .file = FILE, .target = "cs_5_0", .entry = "prefilter_depths16x16_cs"},
      {.name = "XeGTAO_Main", .file = FILE, .target = "cs_5_0", .entry = "main_pass_cs"},
      {.name = "XeGTAO_Normals", .file = FILE, .target = "cs_5_0", .entry = "main_pass_cs", .defines = INPUT_NORMALS},
      {.name = "GTVBAO_Main", .file = FILE, .target = "cs_5_0", .entry = "gtvbao_main_pass_cs"},
      {.name = "GTVBAO_Normals", .file = FILE, .target = "cs_5_0", .entry = "gtvbao_main_pass_cs", .defines = INPUT_NORMALS},
      {.name = "XeGTAO_Temporal", .file = FILE, .target = "cs_5_0", .entry = "temporal_pass_cs", .defines = TEMPORAL},
      {.name = "XeGTAO_Denoise", .file = FILE, .target = "cs_5_0", .entry = "denoise_pass_cs"},
      {.name = "XeGTAO_Final", .file = FILE, .target = "cs_5_0", .entry = "denoise_pass_cs", .defines = FINAL_APPLY},
      {.name = "XeGTAO_Resolve", .file = FILE, .target = "cs_5_0", .entry = "resolve_cs"},
   };
   for (const Shaders::Files::CustomShader& shader : SHADERS)
      Shaders::Files::AddCustom(shader);
}

void Params::SetFov(float vertical_radians, float aspect)
{
   // Pixel-center UVs span [0,1] top to bottom. Flip Y to get view space and scale by tan(half FOV).
   const float y = std::tan(vertical_radians * 0.5f), x = y * aspect;
   ndc_to_view_mul = {2 * x, -2 * y};
   ndc_to_view_add = {-x, y};
}

std::array<uint64_t, Count> ShadersFor(const Params& p, bool normals)
{
   const auto main = p.mode == Mode::GTVBAO ? (normals ? "GTVBAO_Normals"_h : "GTVBAO_Main"_h) : (normals ? "XeGTAO_Normals"_h : "XeGTAO_Main"_h);
   return {"XeGTAO_Prefilter"_h, main, p.denoise_passes > 1 ? "XeGTAO_Denoise"_h : 0, p.denoise_passes ? "XeGTAO_Final"_h : "XeGTAO_Resolve"_h};
}

std::array<uint32_t, 3> Groups(const Params& p, Pass pass)
{
   // Pixels per group. The denoiser does two pixels per thread, the resolve one.
   const uint32_t x = pass == Prefilter || pass == Denoise || (pass == Final && p.denoise_passes) ? 16 : 8, y = pass == Prefilter ? 16 : 8;
   return {(p.width + x - 1) / x, (p.height + y - 1) / y, 1};
}
} // namespace Luma::Effects::XeGTAO
