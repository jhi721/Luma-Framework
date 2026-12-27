#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// The detached overlay's windows, in SDR. Under the UI lock, on the presenting thread except WaitForWork and Release.
namespace Luma {
namespace UI {
namespace Vulkan {
namespace Windows {
// Of all the windows. ImGui's backend has one ring of vertex buffers, and the game's window needs as many more.
constexpr uint32_t MAX_DRAWS = 16;

// With one color attachment that is kept, for the game's window as well. Null after an error.
VkResult CreateRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkFormat format, VkAttachmentLoadOp load, VkImageLayout before, VkImageLayout after,
   VkRenderPass& render_pass);

// Before ImGui's renderer. `queue` is the one that ImGui submits to. GetError tells when it failed.
void Create(std::shared_ptr<const Hooks::Vulkan::DeviceDispatch> dispatch, VkQueue queue, uint32_t queue_family);
// Another one of the same family, once all the work on the last one is over
void SetQueue(VkQueue queue);
// From the one that ImGui makes for the game's window, whose shaders are ImGui's own there
void CreatePipeline(const VkGraphicsPipelineCreateInfo& imgui_info);
// After ImGui's renderer: takes the place of its backend's callbacks. RenderPlatformWindows calls them, once a present.
void SetCallbacks();
// Why there can't be windows, empty when there can. For good. A lost device isn't one of the reasons.
const std::string& GetError();
// Whether the GPU is done with the windows, their presents and those that are gone, after at most that long
bool WaitForWork(uint64_t timeout_ns);
// Before ImGui's renderer, once WaitForWork says so
void Release();
} // namespace Windows
} // namespace Vulkan
} // namespace UI
} // namespace Luma
