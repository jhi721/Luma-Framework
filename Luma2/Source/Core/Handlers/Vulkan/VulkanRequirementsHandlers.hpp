#pragma once

#include "Display/Swapchain.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Validation/Validation.hpp"
#include "Validation/Vulkan/VulkanBufferAddresses.hpp"

// What the features need of the game's instance and device, for VulkanRequirements.cpp. Inline: RequirementsTest builds that file without the handlers.

namespace Luma {
namespace Handlers {
namespace Vulkan {
// Development.Swapchain.Scale
inline bool ScalesSwapchains()
{
   return Display::Swapchain::StartsScaled();
}

// The report of a lost device: what it reads, and the calls that can tell of one
inline bool ReportsLostDevice()
{
   return Validation::WantsDred();
}

inline bool KeepsBufferAddresses(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance_dispatch)
{
   return Validation::Vulkan::BufferAddresses::IsNeeded(physical_device, instance_dispatch);
}

// Passes among the game's, or samplers in place of its own
inline bool DrawsWithGame()
{
   return Game::Registry::HasVulkanDrawCallbacks() || Resources::Samplers::IsNeeded();
}

inline bool UpgradesImages()
{
   return Resources::Mirrors::IsNeeded();
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
