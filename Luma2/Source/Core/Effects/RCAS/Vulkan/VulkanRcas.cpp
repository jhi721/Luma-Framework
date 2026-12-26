#include "Effects/RCAS/Vulkan/VulkanRcas.hpp"

#include "Draw/Draw.hpp"
#include "Effects/RCAS/RcasModule.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Effects {
namespace RCAS {
namespace Vulkan {
bool Draw(VkCommandBuffer command_buffer, const Image& source, const Image& target, float sharpness, float peak)
{
   if (!source || !target)
      return false;
   const VkExtent3D size = target.GetSize();
   const std::optional<SharpenParams> params = Parameters(size.width, size.height, sharpness, peak);
   return params &&
      Luma::Draw::Vulkan::DrawFullscreen(command_buffer,
         {.vertex_shader = "Copy_VS"_h, .pixel_shader = "RCAS_PS"_h, .inputs = {.sources = {&source, 1}, .constants = std::as_bytes(std::span(&*params, 1))}, .target = target});
}
} // namespace Vulkan
} // namespace RCAS
} // namespace Effects
} // namespace Luma
