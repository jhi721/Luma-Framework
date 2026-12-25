#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// The windows of the detached overlay, a popup's too. Each has a surface and a swapchain of its own, in SDR, which Luma presents after the game's.
// With the UI lock held, on the presenting thread but for Release.
namespace Luma {
namespace UI {
namespace Vulkan {
namespace Windows {
// Of all the windows, which the GPU can still be working on. ImGui's backend has one ring of vertex buffers for them and the game's window, which
// needs as many more.
constexpr uint32_t MAX_DRAWS = 16;

// With one color attachment that is kept, for the game's window as well. Null after an error.
VkResult CreateRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkFormat format, VkAttachmentLoadOp load, VkImageLayout before, VkImageLayout after,
   VkRenderPass& render_pass);

// Before ImGui's renderer. `queue` is the one that ImGui submits to. GetError tells when it failed.
void Create(std::shared_ptr<const Hooks::Vulkan::DeviceDispatch> dispatch, VkQueue queue, uint32_t queue_family);
// From the one that ImGui makes for the game's window, whose shaders are ImGui's own there
void CreatePipeline(const VkGraphicsPipelineCreateInfo& imgui_info);
// After ImGui's renderer: takes the place of its backend's callbacks. RenderPlatformWindows calls them, once a present.
void SetCallbacks();
// Why there can't be windows, empty when there can. For good, but for a lost device, which isn't one.
const std::string& GetError();
// Before ImGui's renderer. `presents` on the presenting thread: also waits for the windows' presents, on the queue.
void Release(bool presents);
} // namespace Windows
} // namespace Vulkan
} // namespace UI
} // namespace Luma
