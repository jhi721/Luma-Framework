#include "Effects/SMAA/SmaaModule.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"

#include <span>
#include <vector>

namespace Luma {
namespace Effects {
namespace SMAA {
namespace {
bool enabled = false;
Features features;
} // namespace

void SetEnabled(bool value)
{
   enabled = value;
   if (!value)
      features = {};
}

void SetFeatures(const Features& value) { features = value; }

bool IsEnabled() { return enabled; }

void RegisterResources()
{
   if (!enabled)
      return;
   using namespace Resources::Database;
   for (const std::string name : {"smaa_area_tex", "smaa_area_tex_sharp_u", "smaa_search_tex"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::Texture, .file = name + ".dds"});
   for (const std::string name : {"smaa_edges", "smaa_weights", "smaa_mask", "smaa_source", "smaa_edge_source", "smaa_predication", "smaa_velocity"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange | Invalidation::Idle});
   if (!features.t2x)
      return;
   for (const std::string name : {"smaa_t2x_a", "smaa_t2x_b"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange | Invalidation::Idle});
}

void RegisterShaders()
{
   if (!enabled)
      return;
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr std::string_view FILE = "Core/Luma_SMAA.hlsl";
   static constexpr Define WEIGHTS[] = {{"WEIGHTS", "1"}};
   static constexpr Define SHARP_U[] = {{"WEIGHTS", "1"}, {"SHARP_U", "1"}};
   static constexpr Define BLEND[] = {{"BLEND_PASS", "1"}};
   std::vector<Define> edge;
   if (features.morphological_edges)
      edge.push_back({"SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION", "1"});
   if (features.edgeness_predication || features.depth_predication)
   {
      edge.push_back({"SMAA_PREDICATION_EDGENESS", "1"});
      edge.push_back({"SMAA_PREDICATION_THRESHOLD", "0.5"});
   }
   if (features.depth_predication)
   {
      edge.push_back({"DEPTH_PREDICATION", "1"});
      edge.push_back({"REVERSED_DEPTH", features.reversed_depth ? "true" : "false"});
   }
   const Shaders::Files::CustomShader shaders[] = {
      {.name = "SMAA_Edge_VS", .file = FILE, .target = "vs_5_0", .entry = "smaa_edge_detection_vs"},
      {.name = "SMAA_Edge_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_edge_detection_ps", .defines = edge},
      {.name = "SMAA_Weights_VS", .file = FILE, .target = "vs_5_0", .entry = "smaa_blending_weight_calculation_vs"},
      {.name = "SMAA_Weights_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_blending_weight_calculation_ps", .defines = WEIGHTS},
      {.name = "SMAA_SharpU_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_blending_weight_calculation_ps", .defines = SHARP_U},
      {.name = "SMAA_Blend_VS", .file = FILE, .target = "vs_5_0", .entry = "smaa_neighborhood_blending_vs"},
      {.name = "SMAA_Blend_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_neighborhood_blending_ps", .defines = BLEND},
   };
   for (const Shaders::Files::CustomShader& shader : shaders)
      Shaders::Files::AddCustom(shader);
   if (!features.t2x)
      return;
   // The weights pass gets the phase's subsample in CustomData4
   static constexpr Define T2X_WEIGHTS[] = {{"WEIGHTS", "1"}, {"SMAA_SUBSAMPLE_INDICES", "float4(LumaData.CustomData4.xxx, 0.0)"}};
   static constexpr Define T2X_BLEND_PIXELS[] = {{"BLEND_PASS", "1"}, {"SMAA_REPROJECTION", "1"}, {"SMAA_VELOCITY_PIXELS_TO_PREVIOUS", "1"}};
   static constexpr Define T2X_BLEND_UV[] = {{"BLEND_PASS", "1"}, {"SMAA_REPROJECTION", "1"}, {"SMAA_VELOCITY_UV_TO_PREVIOUS", "1"}};
   const std::span<const Define> T2X_BLEND = features.t2x_uv_velocity ? T2X_BLEND_UV : T2X_BLEND_PIXELS;
   const Shaders::Files::CustomShader T2X_SHADERS[] = {
      {.name = "SMAA_T2x_Weights_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_blending_weight_calculation_ps", .defines = T2X_WEIGHTS},
      {.name = "SMAA_T2x_Blend_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_neighborhood_blending_ps", .defines = T2X_BLEND},
      {.name = "SMAA_T2x_Resolve_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_resolve_ps", .defines = T2X_BLEND},
   };
   for (const Shaders::Files::CustomShader& shader : T2X_SHADERS)
      Shaders::Files::AddCustom(shader);
}

Resources::Database::CustomData Parameters(UINT width, UINT height, const Options& options, bool predication)
{
   return {width, height, predication ? options.predication_tolerance : 0.f, float((options.edge_detection == EdgeDetection::Luma ? 1 : 0) | (options.gamma_encoded ? 2 : 0))};
}
} // namespace SMAA
} // namespace Effects
} // namespace Luma
