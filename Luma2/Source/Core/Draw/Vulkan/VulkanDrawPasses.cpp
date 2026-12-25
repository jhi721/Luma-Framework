#include <algorithm>

#include "Draw/Draw.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma {
namespace Draw {
namespace {
using Vulkan::Image;

bool Dispatch(VkCommandBuffer command_buffer, uint64_t shader, const Image& source, const Image& target)
{
   const bool lut = shader == "NormalizeLUT3D"_h;
   const bool mips = shader == "GenerateSanitizedMip_CS"_h;
   const VkExtent3D& size = target.extent;
   if (!Settings::IsEnabled() || !target || source.image == target.image || target.samples != VK_SAMPLE_COUNT_1_BIT || target.range.baseMipLevel != 0 ||
      target.type != (lut ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D) || target.range.layerCount != 1 || (lut && (size.width < 2 || size.height < 2 || size.depth < 2)))
      return false;
   if (source &&
      (source.type != target.type || source.extent.width != size.width || source.extent.height != size.height || source.extent.depth != size.depth ||
         source.range.layerCount != 1 || source.samples != VK_SAMPLE_COUNT_1_BIT))
      return false;
   const uint32_t passes = mips ? target.range.levelCount - 1 : 1;
   for (uint32_t i = 0; i < passes; i++)
   {
      const uint32_t mip = mips ? i + 1 : 0;
      Vulkan::ComputePass pass = {.shader = shader,
         .inputs = {.sources = {&source, 1}, .linear_first = lut},
         .groups = {(std::max(size.width >> mip, 1u) + 7) / 8, (std::max(size.height >> mip, 1u) + 7) / 8, (size.depth + 7) / 8}};
      for (uint32_t slot = 0; slot < (mips ? 2u : 1u); slot++)
      {
         pass.outputs[slot] = target;
         pass.outputs[slot].range.baseMipLevel = i + slot;
         pass.outputs[slot].range.levelCount = 1;
      }
      if (!Vulkan::DispatchCompute(command_buffer, pass))
         return false;
   }
   return true;
}
} // namespace

bool SanitizeRGBA(VkCommandBuffer command_buffer, const Image& texture) { return Dispatch(command_buffer, "SanitizeRGBA_CS"_h, {}, texture); }

bool SanitizeAlpha(VkCommandBuffer command_buffer, const Image& texture) { return Dispatch(command_buffer, "SanitizeAlpha"_h, {}, texture); }

bool GenerateSanitizedMips(VkCommandBuffer command_buffer, const Image& texture) { return Dispatch(command_buffer, "GenerateSanitizedMip_CS"_h, {}, texture); }

bool KarisAverage(VkCommandBuffer command_buffer, const Image& source, const Image& target) { return source && Dispatch(command_buffer, "KarisAverage"_h, source, target); }

bool NormalizeLUT3D(VkCommandBuffer command_buffer, const Image& source, const Image& target) { return source && Dispatch(command_buffer, "NormalizeLUT3D"_h, source, target); }
} // namespace Draw
} // namespace Luma
