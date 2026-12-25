#pragma once

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Effects {
namespace SR {
void UpdateAtPresent(VkDevice device);

Type GetActiveType(VkDevice device);
int GetJitterPhases(VkDevice device);

namespace Vulkan {
// Of the whole image, zero for one that's gone
Math::uint2 GetMipsAndLayers(const Hooks::Vulkan::DeviceDispatch& dispatch, const Resources::Database::Vulkan::Image& image);

// Before the game presents: waits for the 64 bit helper of a 32 bit game, up to a limit
void FinishDraws(const Hooks::Vulkan::DeviceDispatch& dispatch);

// After Draw::Vulkan's. Nothing where no draw event could call it.
void OnCreateDevice(VkDevice device);
// While the device lives, after the command buffers are forgotten (Tracking::Vulkan): nothing recorded uses the providers then
void OnDestroyDevice(const Hooks::Vulkan::DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
