#include "Handlers/Vulkan/VulkanDrawHandlers.hpp"

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/Vulkan/VulkanDrawEvents.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace MotionVectors = Effects::MotionVectors::Vulkan;
namespace Scaling = Resources::Scaling::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;

namespace {
// `call`: as the trace and the events show it
template <auto FUNCTION, typename... Arguments>
void RunCall(const DeviceDispatch& dispatch, const Vk::Call& call, VkCommandBuffer command_buffer, Arguments... arguments)
{
   if (Upgrades::IsRefused(dispatch, command_buffer))
      return;
   Variants::BindLuma(dispatch, command_buffer, call.compute);
   const auto original = [&] { (dispatch.functions.*FUNCTION)(command_buffer, arguments...); };
   if (dispatch.objects)
      HandleCall(dispatch, command_buffer, call, std::cref(original)); // By reference: a std::function with what most of them capture would allocate
   else
      original();
}
} // namespace

void HandleCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Vk::Call& call, const std::function<void()>& original)
{
   const bool scales = Scaling::ScalesViewports();
   if (scales)
      Scaling::BeforeCall(dispatch, command_buffer, call.compute);
   if (Upgrades::FollowsCalls(dispatch))
      Upgrades::OnCall(dispatch, command_buffer, call.compute);
   const auto handle = [&](const std::function<void()>& run) {
#if DEVELOPMENT
      Trace::Vulkan::HandleCall(dispatch, command_buffer, call, run);
#else
      Game::DrawEvents::Vulkan::Run(dispatch, command_buffer, call, run);
#endif
   };
   if (call.compute || (!scales && !dispatch.motion_vectors))
      handle(original);
   else
   {
      handle([&] {
         Scaling::BindRects(dispatch, command_buffer);
         MotionVectors::OnDraw(dispatch, command_buffer, call);
         original();
      });
   }
   if (call.compute)
      Vk::OnDispatchWrites(dispatch, command_buffer);
   if (scales)
      Scaling::AfterCall(dispatch, command_buffer, call.compute);
}

void CmdDraw(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance)
{
   RunCall<&DeviceFunctions::CmdDraw>(dispatch, {.count = count, .instances = instances, .first = first, .first_instance = first_instance}, command_buffer, count, instances, first, first_instance);
}

void CmdDrawIndexed(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
   RunCall<&DeviceFunctions::CmdDrawIndexed>(dispatch, {.indexed = true, .count = count, .instances = instances, .first = first, .base_vertex = vertex_offset, .first_instance = first_instance},
      command_buffer, count, instances, first, vertex_offset, first_instance);
}

void CmdDispatch(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z)
{
   RunCall<&DeviceFunctions::CmdDispatch>(dispatch, {.compute = true, .groups = {x, y, z}}, command_buffer, x, y, z);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
