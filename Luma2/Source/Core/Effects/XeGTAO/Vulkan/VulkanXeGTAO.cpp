#include "Effects/XeGTAO/Vulkan/VulkanXeGTAO.hpp"

#include <algorithm>

#include "Draw/Draw.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma::Effects::XeGTAO::Vulkan {
bool Draw(VkCommandBuffer command_buffer, const Image& depth, const Image& output, const Params& p, const Image& normals, const Temporal* temporal, const Image& motion_vectors)
{
   namespace DB = Resources::Database;
   if (!IsEnabled() || !Settings::IsEnabled() || !depth || !output || !Valid(p) || (temporal && !Valid(*temporal)))
      return false;
   for (const Image* image : {&depth, &output, &normals, &motion_vectors})
   {
      const VkExtent3D size = image->GetSize();
      if (*image && (image->type != VK_IMAGE_TYPE_2D || image->samples != VK_SAMPLE_COUNT_1_BIT || size.width != p.width || size.height != p.height || (image != &output && image->image == output.image)))
         return false;
   }
   const Hooks::Vulkan::DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch)
      return false;
   const VkDevice device = dispatch->device;
   const std::array<uint64_t, Count> shaders = ShadersFor(p, bool(normals));
   if (!std::ranges::all_of(shaders, [&](uint64_t shader) { return shader == 0 || DB::HasShader(device, shader); }) || (temporal && !DB::HasShader(device, "XeGTAO_Temporal"_h)))
      return false;

   static const std::array LUT = HilbertLut();
   const auto lut = DB::GetTexture(device, "xegtao_lut"_h, DB::Vulkan::TextureDesc{.width = 64, .height = 64, .format = VK_FORMAT_R16_UINT, .data = std::as_bytes(std::span(LUT))});
   const auto pyramid = DB::GetTexture(device, "xegtao_depth"_h,
      DB::Vulkan::TextureDesc{.width = p.width, .height = p.height, .mips = DEPTH_MIPS, .format = VK_FORMAT_R32_SFLOAT, .usage = VK_IMAGE_USAGE_STORAGE_BIT});
   if (!lut || !pyramid)
      return false;
   std::array<Image, 2> ao;
   for (uint32_t i = 0; i < (p.denoise_passes > 1 || temporal ? 2u : 1u); ++i)
   {
      const auto texture = DB::GetTexture(device, i ? "xegtao_ping"_h : "xegtao_ao"_h, p.width, p.height, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
      if (!texture)
         return false;
      ao[i] = *texture;
   }

   // This frame's, then the last one's
   std::array<Image, 2> history;
   bool restarts = temporal && temporal->reset;
   if (temporal)
   {
      // The last frame's stays at its own size
      const auto get_name = [&](uint32_t frame) { return (p.noise_index + frame) % 2 ? "xegtao_history_odd"_h : "xegtao_history_even"_h; };
      const auto previous = HasOtherSize(p, *temporal) ? DB::FindTexture(device, get_name(1)) : std::nullopt;
      const VkExtent3D previous_size = previous ? previous->GetSize() : VkExtent3D{};
      const bool continues = previous && previous_size.width == temporal->previous_size[0] && previous_size.height == temporal->previous_size[1];
      for (uint32_t i = 0; i < 2; ++i)
      {
         if (i == 1 && continues)
         {
            history[1] = *previous;
            break;
         }
         const auto texture = DB::GetTexture(device, get_name(i), p.width, p.height, VK_FORMAT_R16G16_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
         if (!texture)
            return false;
         history[i] = *texture;
         restarts |= texture->created && !continues;
      }
   }

   const Constants constants = Parameters(p, temporal != nullptr);
   const auto dispatch_pass = [&](Pass pass, std::initializer_list<Image> sources, const std::array<Image, Luma::Draw::Vulkan::MAX_OUTPUTS>& outputs) {
      return Luma::Draw::Vulkan::DispatchCompute(command_buffer,
         {.shader = shaders[pass], .inputs = {.sources = {sources.begin(), sources.size()}, .constants = std::as_bytes(std::span(&constants, 1))}, .outputs = outputs, .groups = Groups(p, pass)});
   };
   std::array<Image, Luma::Draw::Vulkan::MAX_OUTPUTS> mips;
   for (uint32_t i = 0; i < DEPTH_MIPS; ++i)
   {
      mips[i] = *pyramid;
      mips[i].range.baseMipLevel = i;
      mips[i].range.levelCount = 1;
   }
   if (!dispatch_pass(Prefilter, {depth}, mips) || !dispatch_pass(Main, {*pyramid, normals, *lut}, {ao[0]}))
      return false;
   uint32_t current = 0;
   if (temporal)
   {
      const TemporalPassConstants temporal_constants = TemporalParameters(p, *temporal, bool(motion_vectors), restarts);
      const std::array<Image, 4> sources = {ao[0], history[1], motion_vectors, depth};
      if (!Luma::Draw::Vulkan::DispatchCompute(command_buffer, {.shader = "XeGTAO_Temporal"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&temporal_constants, 1))}, .outputs = {ao[1], history[0]}, .groups = Groups(p, Main)}))
         return false;
      current = 1;
   }
   for (uint32_t i = 1; i < p.denoise_passes; ++i)
   {
      if (!dispatch_pass(Denoise, {ao[current]}, {ao[current ^ 1]}))
         return false;
      current ^= 1;
   }
   return dispatch_pass(Final, {ao[current]}, {output});
}
} // namespace Luma::Effects::XeGTAO::Vulkan
