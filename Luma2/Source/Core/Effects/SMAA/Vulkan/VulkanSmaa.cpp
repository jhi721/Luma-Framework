#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>

#include "Draw/Draw.hpp"
#include "Effects/SMAA/SmaaModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace Vulkan {
namespace {
namespace DB = Resources::Database;

std::mutex history_mutex;
// Which of the two T2x targets the device's frame writes, flipped by every resolve
std::map<VkDevice, uint32_t> history_index;

bool Matches(const Image& input, const Image& target)
{
   const VkExtent3D size = input.GetSize(), wanted = target.GetSize();
   return input.image != target.image && input.type == VK_IMAGE_TYPE_2D && input.samples == VK_SAMPLE_COUNT_1_BIT && size.width == wanted.width && size.height == wanted.height;
}
} // namespace

bool Draw(VkCommandBuffer command_buffer, const Image& source, const Image& target, const Options& options, const Image& edge_source, const Image& predication,
   const TemporalInputs& temporal)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !source || !target)
      return false;
   for (const Image* input : {&source, &edge_source, &predication, &temporal.velocity})
      if (*input && !Matches(*input, target))
         return false;
   const Hooks::Vulkan::DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch)
      return false;
   const VkDevice device = dispatch->device;
   const bool is_temporal = bool(temporal.velocity);
   const uint64_t weights_shader = is_temporal ? temporal.weights_shader : "SMAA_Weights_PS"_h;
   const uint64_t blend_shader = is_temporal ? temporal.blend_shader : "SMAA_Blend_PS"_h;
   for (const uint64_t shader : {"SMAA_Edge_VS"_h, "SMAA_Edge_PS"_h, "SMAA_Weights_VS"_h, weights_shader, "SMAA_Blend_VS"_h, blend_shader})
      if (!DB::HasShader(device, shader))
         return false;
   const VkExtent3D size = target.GetSize();
   const auto area = DB::FindTexture(device, options.area_texture == AreaTexture::SharpU ? "smaa_area_tex_sharp_u"_h : "smaa_area_tex"_h);
   const auto search = DB::FindTexture(device, "smaa_search_tex"_h);
   const auto edges = DB::GetTexture(device, "smaa_edges"_h, size.width, size.height, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   const auto weights = DB::GetTexture(device, "smaa_weights"_h, size.width, size.height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   // The pixels with an edge, at the passes' depth of zero
   const auto mask = DB::GetTexture(device, "smaa_mask"_h, size.width, size.height, VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   if (!area || !search || !edges || !weights || !mask)
      return false;
   const DB::CustomData parameters = Parameters(size.width, size.height, options, bool(predication));
   DB::CustomData weights_parameters = parameters;
   if (is_temporal)
      weights_parameters.custom_data_4 = temporal.subsample;
   // Named, not tagged: command buffers recorded at once each read their own
   const auto pass = [&](uint64_t vertex_shader, uint64_t pixel_shader, const DB::CustomData& custom, const Image& output, std::initializer_list<Luma::Draw::Vulkan::NamedImage> named,
                        const Luma::Draw::Vulkan::DepthTarget& depth = {}) {
      return Luma::Draw::Vulkan::DrawFullscreen(command_buffer,
         {.vertex_shader = vertex_shader, .pixel_shader = pixel_shader, .custom = custom, .inputs = {.named = {named.begin(), named.size()}}, .target = output, .depth = depth, .clear = bool(depth.image)});
   };
   return pass("SMAA_Edge_VS"_h, "SMAA_Edge_PS"_h, parameters, *edges,
             {{"smaa_edge_source"_h, edge_source ? edge_source : source}, {"smaa_predication"_h, predication ? predication : source}}, {.image = *mask, .write = true}) &&
      pass("SMAA_Weights_VS"_h, weights_shader, weights_parameters, *weights, {{"smaa_edges"_h, *edges}, {"smaa_area_tex"_h, *area}, {"smaa_search_tex"_h, *search}},
         {.image = *mask, .compare = VK_COMPARE_OP_EQUAL}) &&
      pass("SMAA_Blend_VS"_h, blend_shader, parameters, target, {{"smaa_source"_h, source}, {"smaa_weights"_h, *weights}, {"smaa_velocity"_h, temporal.velocity}});
}

bool DrawT2x(VkCommandBuffer command_buffer, const Image& source, const Image& target, const T2xInputs& inputs, const Options& options, const Image& edge_source,
   const Image& predication)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !source || !target || !inputs.velocity || !Matches(source, target) || !Matches(inputs.velocity, target))
      return false;
   const Hooks::Vulkan::DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch || !DB::HasShader(dispatch->device, "SMAA_T2x_Resolve_PS"_h))
      return false;
   const std::scoped_lock lock(history_mutex);
   uint32_t& index = history_index[dispatch->device];
   const VkExtent3D size = target.GetSize();
   constexpr std::array HISTORY = {"smaa_t2x_a"_h, "smaa_t2x_b"_h};
   // Linear color, the velocity's length in alpha
   const auto get = [&](uint64_t name) { return DB::GetTexture(dispatch->device, name, size.width, size.height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT); };
   const auto current = get(HISTORY[index]), previous = get(HISTORY[index ^ 1]);
   if (!current || !previous ||
      !Draw(command_buffer, source, *current, options, edge_source, predication, {"SMAA_T2x_Weights_PS"_h, "SMAA_T2x_Blend_PS"_h, inputs.velocity, inputs.subsample}))
      return false;
   const bool valid = inputs.history_valid && !previous->created && !current->created;
   // The resolve is the blend's build: its inputs have the blend's names
   const Luma::Draw::Vulkan::NamedImage named[] = {
      {"smaa_source"_h, *current}, {"smaa_weights"_h, valid ? *previous : *current}, {"smaa_velocity"_h, inputs.velocity}};
   if (!Luma::Draw::Vulkan::DrawFullscreen(command_buffer,
          {.name = "SMAA T2x Resolve",
             .vertex_shader = "Copy_VS"_h,
             .pixel_shader = "SMAA_T2x_Resolve_PS"_h,
             .custom = Parameters(size.width, size.height, options, false),
             .inputs = {.named = named},
             .target = target}))
      return false;
   index ^= 1;
   return true;
}

void ReleaseDeviceObjects(VkDevice device)
{
   const std::scoped_lock lock(history_mutex);
   history_index.erase(device);
}
} // namespace Vulkan
} // namespace SMAA
} // namespace Effects
} // namespace Luma
