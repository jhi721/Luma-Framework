#include "Effects/Bloom/Vulkan/VulkanBloom.hpp"

#include <algorithm>

#include "Draw/Draw.hpp"
#include "Effects/Bloom/BloomModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma::Effects::Bloom::Vulkan {
namespace {
namespace DB = Resources::Database;

// The pyramid alone without a target
bool Run(VkCommandBuffer command_buffer, const Image& source, const Image& target, Image* result, const Params& params, const Luma::Draw::Vulkan::Inputs& prefilter_inputs)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !source || source.type != VK_IMAGE_TYPE_2D || source.samples != VK_SAMPLE_COUNT_1_BIT || source.image == target.image)
      return false;
   const Hooks::Vulkan::DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch)
      return false;
   const VkExtent3D source_size = source.GetSize(), target_size = target ? target.GetSize() : VkExtent3D{};
   const Pyramid plan = Plan(params, {source_size.width, source_size.height}, {target_size.width, target_size.height});
   const std::span passes(plan.passes.data(), plan.count);
   if (passes.empty() || !DB::HasShader(dispatch->device, "Bloom_VS"_h) || !std::ranges::all_of(passes, [&](const Pass& pass) { return DB::HasShader(dispatch->device, pass.shader); }))
      return false;
   std::array<Image, TARGET + 1> images;
   images[SOURCE] = source;
   images[TARGET] = target;
   for (const Pass& pass : passes)
   {
      if (pass.output != TARGET)
      {
         const auto texture = DB::GetTexture(dispatch->device, Entry(pass.output), pass.size.x, pass.size.y, Utils::Format::Vulkan::FromDXGI(FORMAT), VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
         if (!texture)
            return false;
         images[pass.output] = *texture;
      }
      // Named, not tagged: command buffers recorded at once each read their own
      const Luma::Draw::Vulkan::NamedImage named[] = {{"bloom_source"_h, images[pass.first]}, {"bloom_detail"_h, images[pass.second]}};
      Luma::Draw::Vulkan::Inputs inputs = params.prefilter_shader && pass.shader == params.prefilter_shader ? prefilter_inputs : Luma::Draw::Vulkan::Inputs();
      inputs.named = named;
      if (!Luma::Draw::Vulkan::DrawFullscreen(command_buffer,
             {.vertex_shader = "Bloom_VS"_h,
                .pixel_shader = pass.shader,
                .custom = pass.custom,
                .inputs = inputs,
                .target = images[pass.output]}))
         return false;
   }
   if (result)
      *result = images[plan.result];
   return true;
}
} // namespace

bool GeneratePyramid(VkCommandBuffer command_buffer, const Image& source, Image& result, const Params& params, const Luma::Draw::Vulkan::Inputs& prefilter_inputs)
{
   result = {};
   return Run(command_buffer, source, {}, &result, params, prefilter_inputs);
}

bool Draw(VkCommandBuffer command_buffer, const Image& source, const Image& target, const Params& params, const Luma::Draw::Vulkan::Inputs& prefilter_inputs)
{
   return target && Run(command_buffer, source, target, nullptr, params, prefilter_inputs);
}
} // namespace Luma::Effects::Bloom::Vulkan
