#include "UI/Vulkan/VulkanOverlayWindows.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>
#define IMGUI_IMPL_VULKAN_NO_PROTOTYPES
#include <backends/imgui_impl_vulkan.h>

#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "UI/Overlay.hpp"

namespace Luma {
namespace UI {
namespace Vulkan {
namespace Windows {
namespace {
// ImGui's own colors, as they are
constexpr VkSurfaceFormatKHR FORMAT = {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
// For a window that closes. Not for ever, the queue may be waiting for what this thread has yet to do.
constexpr uint64_t WAIT_NS = 2'000'000'000;

struct Draw
{
   VkCommandPool command_pool = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   VkSemaphore acquired = VK_NULL_HANDLE;
   bool in_flight = false;
   // A present has no fence: this one comes after its own on the queue
   VkFence presented = VK_NULL_HANDLE;
   bool is_presenting = false;
};

struct Image
{
   VkImageView view = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   VkSemaphore rendered = VK_NULL_HANDLE; // The present's, which no fence follows: goes after the swapchain
};

struct Window
{
   VkSurfaceKHR surface = VK_NULL_HANDLE;
   VkPresentModeKHR present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   VkExtent2D extent = {};
   bool outdated = true;
   std::vector<Image> images;
   std::array<Draw, 3> draws;
   uint32_t draw = 0;
   std::optional<uint32_t> drawn_image; // To present
};

struct State
{
   std::shared_ptr<const Hooks::Vulkan::DeviceDispatch> dispatch;
   std::shared_ptr<const Hooks::Vulkan::InstanceDispatch> instance;
   VkQueue queue = VK_NULL_HANDLE;
   uint32_t queue_family = 0;
   VkRenderPass render_pass = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   std::map<ImGuiID, Window> windows; // By viewport. Not in its RendererUserData, which ImGui's backend takes for its own.
   std::vector<Window> closed; // The GPU still works on them
   std::string error; // The first one
   bool is_lost = false; // The device, which is the game's to handle

   bool CanDraw() const { return error.empty() && !is_lost; }
};

std::optional<State> state;

bool Check(std::string_view call, VkResult result)
{
   if (result == VK_ERROR_DEVICE_LOST)
      state->is_lost = true;
   else if (result != VK_SUCCESS && state->error.empty())
      state->error = std::format("{} failed ({})", call, int32_t(result));
   return result == VK_SUCCESS;
}

bool IsDone(Draw& draw, uint64_t timeout)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   if (draw.in_flight && !Hooks::Vulkan::IsOver(dispatch.functions, dispatch.device, draw.fence, timeout))
      return false;
   draw.in_flight = false;
   if (draw.is_presenting && !Hooks::Vulkan::IsOver(dispatch.functions, dispatch.device, draw.presented, timeout))
      return false;
   draw.is_presenting = false;
   return true;
}

bool IsDone(Window& window, uint64_t timeout)
{
   return std::ranges::all_of(window.draws, [&](Draw& draw) { return IsDone(draw, timeout); });
}

// Once IsDone says so, as DestroyWindow. A swapchain that replaces it has to be made first.
void DestroySwapchain(VkSwapchainKHR swapchain, std::vector<Image>& images)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   for (const Image& image : images)
   {
      dispatch.functions.DestroyFramebuffer(dispatch.device, image.framebuffer, nullptr);
      dispatch.functions.DestroyImageView(dispatch.device, image.view, nullptr);
   }
   if (swapchain != VK_NULL_HANDLE)
      dispatch.destroy_swapchain(dispatch.device, swapchain, nullptr);
   for (const Image& image : images)
      dispatch.functions.DestroySemaphore(dispatch.device, image.rendered, nullptr);
   images.clear();
}

void DestroyWindow(Window& window)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   DestroySwapchain(window.swapchain, window.images);
   for (const Draw& draw : window.draws)
   {
      dispatch.functions.DestroySemaphore(dispatch.device, draw.acquired, nullptr);
      dispatch.functions.DestroyFence(dispatch.device, draw.fence, nullptr);
      dispatch.functions.DestroyFence(dispatch.device, draw.presented, nullptr);
      dispatch.functions.DestroyCommandPool(dispatch.device, draw.command_pool, nullptr);
   }
   if (window.surface != VK_NULL_HANDLE)
      state->instance->destroy_surface(dispatch.instance, window.surface, nullptr);
}

// A mode that never waits for the display: this is the thread that presents the game
bool ChoosePresentMode(Window& window)
{
   const auto get_modes = state->instance->get_physical_device_surface_present_modes;
   uint32_t count = 0;
   get_modes(state->dispatch->physical_device, window.surface, &count, nullptr);
   std::vector<VkPresentModeKHR> modes(count);
   if (!Check("vkGetPhysicalDeviceSurfacePresentModesKHR", get_modes(state->dispatch->physical_device, window.surface, &count, modes.data())))
      return false;
   constexpr std::array WANTED = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
   const auto found = std::ranges::find_first_of(WANTED, modes);
   if (found == WANTED.end())
   {
      state->error = "its window can't be presented without VSync";
      return false;
   }
   window.present_mode = *found;
   return true;
}

bool HasFormat(const Window& window)
{
   const auto get_formats = state->instance->get_physical_device_surface_formats;
   uint32_t count = 0;
   get_formats(state->dispatch->physical_device, window.surface, &count, nullptr);
   std::vector<VkSurfaceFormatKHR> formats(count);
   if (!Check("vkGetPhysicalDeviceSurfaceFormatsKHR", get_formats(state->dispatch->physical_device, window.surface, &count, formats.data())))
      return false;
   if (std::ranges::any_of(formats, [](const VkSurfaceFormatKHR& format) { return format.format == FORMAT.format && format.colorSpace == FORMAT.colorSpace; }))
      return true;
   state->error = "its window has no SDR format";
   return false;
}

bool CreateObjects(Window& window, HWND hwnd)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   const VkWin32SurfaceCreateInfoKHR surface_info = {
      .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = GetModuleHandleW(nullptr), .hwnd = hwnd};
   if (!Check("vkCreateWin32SurfaceKHR", state->instance->create_win32_surface(dispatch.instance, &surface_info, nullptr, &window.surface)))
      return false;
   VkBool32 supported = VK_FALSE;
   if (!Check("vkGetPhysicalDeviceSurfaceSupportKHR",
          state->instance->get_physical_device_surface_support(dispatch.physical_device, state->queue_family, window.surface, &supported)))
      return false;
   if (!supported)
   {
      state->error = std::format("the game's queue family {} can't present to its window", state->queue_family);
      return false;
   }
   if (!HasFormat(window) || !ChoosePresentMode(window))
      return false;
   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   return std::ranges::all_of(window.draws, [&](Draw& draw) {
      return Check("vkCreateCommandPool", Hooks::Vulkan::CreateCommandBuffer(dispatch, state->queue_family, draw.command_pool, draw.command_buffer)) &&
         Check("vkCreateFence", dispatch.functions.CreateFence(dispatch.device, &fence_info, nullptr, &draw.fence)) &&
         Check("vkCreateFence", dispatch.functions.CreateFence(dispatch.device, &fence_info, nullptr, &draw.presented)) &&
         Check("vkCreateSemaphore", dispatch.functions.CreateSemaphore(dispatch.device, &semaphore_info, nullptr, &draw.acquired));
   });
}

bool CreateImages(Window& window)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   const std::vector<VkImage> handles = dispatch.GetSwapchainImages(window.swapchain);
   if (handles.empty())
      return Check("vkGetSwapchainImagesKHR", VK_ERROR_OUT_OF_HOST_MEMORY);
   for (const VkImage handle : handles)
   {
      Image& image = window.images.emplace_back();
      const VkImageViewCreateInfo view_info = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = handle,
         .viewType = VK_IMAGE_VIEW_TYPE_2D,
         .format = FORMAT.format,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      if (!Check("vkCreateImageView", dispatch.functions.CreateImageView(dispatch.device, &view_info, nullptr, &image.view)))
         return false;
      const VkFramebufferCreateInfo framebuffer_info = {
         .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
         .renderPass = state->render_pass,
         .attachmentCount = 1,
         .pAttachments = &image.view,
         .width = window.extent.width,
         .height = window.extent.height,
         .layers = 1,
      };
      if (!Check("vkCreateFramebuffer", dispatch.functions.CreateFramebuffer(dispatch.device, &framebuffer_info, nullptr, &image.framebuffer)) ||
         !Check("vkCreateSemaphore", dispatch.functions.CreateSemaphore(dispatch.device, &semaphore_info, nullptr, &image.rendered)))
         return false;
   }
   return true;
}

// In the window's size now, in place of the last one. False when there is none to draw to: later if it's minimized or the GPU still works on the last
// one, never after an error.
bool CreateSwapchain(Window& window)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   VkSurfaceCapabilitiesKHR capabilities = {};
   if (!Check("vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
          state->instance->get_physical_device_surface_capabilities(dispatch.physical_device, window.surface, &capabilities)))
      return false;
   if (capabilities.currentExtent.width == 0 || capabilities.currentExtent.height == 0)
      return false;
   if (!IsDone(window, 0))
      return false;
   const uint32_t max_images = (capabilities.maxImageCount != 0 ? capabilities.maxImageCount : UINT32_MAX);
   const VkSwapchainCreateInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .surface = window.surface,
      .minImageCount = std::min(std::max(capabilities.minImageCount, 3u), max_images),
      .imageFormat = FORMAT.format,
      .imageColorSpace = FORMAT.colorSpace,
      .imageExtent = capabilities.currentExtent,
      .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .preTransform = capabilities.currentTransform,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = window.present_mode,
      .clipped = VK_TRUE,
      .oldSwapchain = window.swapchain,
   };
   VkSwapchainKHR created = VK_NULL_HANDLE;
   VkResult result;
   {
      // As the game's: a driver that presents with DXGI makes a swapchain there, which Luma's DXGI hooks have to know for Vulkan's
      const Hooks::Scope::Suspension suspension;
      const Display::Swapchain::Vulkan::CreationScope creation(dispatch.device, nullptr);
      result = dispatch.create_swapchain(dispatch.device, &info, nullptr, &created);
   }
   DestroySwapchain(std::exchange(window.swapchain, created), window.images);
   if (!Check("vkCreateSwapchainKHR", result))
      return false;
   window.extent = info.imageExtent;
   window.outdated = false;
   return CreateImages(window);
}

// The ones that are still going on
uint32_t CountDraws()
{
   uint32_t count = 0;
   for (auto& [viewport, window] : state->windows)
      count += uint32_t(std::ranges::count_if(window.draws, [](Draw& draw) { return !IsDone(draw, 0); }));
   return count;
}

// After an error state->error ends the windows
void RecordAndSubmit(Window& window, Draw& draw, const Image& image, const ImDrawData& imgui_data)
{
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   const VkCommandBufferBeginInfo begin_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   if (!Check("vkBeginCommandBuffer", functions.BeginCommandBuffer(draw.command_buffer, &begin_info)))
      return;
   const VkClearValue clear = {.color = {.float32 = {0.f, 0.f, 0.f, 1.f}}};
   const VkRenderPassBeginInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = state->render_pass,
      .framebuffer = image.framebuffer,
      .renderArea = {{0, 0}, window.extent},
      .clearValueCount = 1,
      .pClearValues = &clear,
   };
   functions.CmdBeginRenderPass(draw.command_buffer, &pass_info, VK_SUBPASS_CONTENTS_INLINE);
   ImDrawData data = imgui_data;
   data.OwnerViewport = ImGui::GetMainViewport(); // Has the vertex buffers
   data.FramebufferScale = ImVec2(1.f, 1.f); // Not the one of the game's image in its window
   ImGui_ImplVulkan_RenderDrawData(&data, draw.command_buffer, state->pipeline);
   functions.CmdEndRenderPass(draw.command_buffer);
   if (!Check("vkEndCommandBuffer", functions.EndCommandBuffer(draw.command_buffer)))
      return;
   functions.ResetFences(dispatch.device, 1, &draw.fence);
   draw.in_flight = Check("vkQueueSubmit",
      Hooks::Vulkan::Submit(dispatch, state->queue, draw.command_buffer, {&draw.acquired, 1}, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, image.rendered, draw.fence));
}

// ---- ImGui's callbacks ----

Window* FindWindow(const ImGuiViewport* viewport)
{
   if (!state || !state->CanDraw())
      return nullptr;
   const auto found = state->windows.find(viewport->ID);
   return found != state->windows.end() ? &found->second : nullptr;
}

void CreatePlatformWindow(ImGuiViewport* viewport)
{
   if (state && state->CanDraw())
      CreateObjects(state->windows[viewport->ID], static_cast<HWND>(viewport->PlatformHandleRaw));
}

void DestroyClosed(uint64_t timeout)
{
   std::erase_if(state->closed, [&](Window& window) {
      const bool is_done = IsDone(window, timeout);
      if (is_done)
         DestroyWindow(window);
      return is_done;
   });
}

// ImGui calls it for the game's window too, and after Release
void DestroyPlatformWindow(ImGuiViewport* viewport)
{
   if (!state)
      return;
   const auto found = state->windows.find(viewport->ID);
   if (found == state->windows.end())
      return;
   if (IsDone(found->second, WAIT_NS))
      DestroyWindow(found->second);
   else
      state->closed.push_back(std::move(found->second));
   state->windows.erase(found);
}

void SetPlatformWindowSize(ImGuiViewport* viewport, ImVec2)
{
   if (Window* const window = FindWindow(viewport))
      window->outdated = true;
}

// Left out while the GPU or the display has no room for it: the game's frame doesn't wait for it
void RenderPlatformWindow(ImGuiViewport* viewport, void*)
{
   Window* const window = FindWindow(viewport);
   if (window)
      DestroyClosed(0);
   if (!window || !viewport->DrawData || (window->outdated && !CreateSwapchain(*window)))
      return;
   // The window has got smaller, which ImGui sees in its next frame
   const ImVec2 size = viewport->DrawData->DisplaySize;
   if (size.x > float(window->extent.width) || size.y > float(window->extent.height))
      return;
   Draw& draw = window->draws[window->draw];
   if (CountDraws() >= MAX_DRAWS || !IsDone(draw, 0))
      return;
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   uint32_t image = 0;
   const VkResult result = dispatch.acquire_next_image(dispatch.device, window->swapchain, 0, draw.acquired, VK_NULL_HANDLE, &image);
   if (result == VK_ERROR_OUT_OF_DATE_KHR)
      window->outdated = true;
   else if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
   {
      RecordAndSubmit(*window, draw, window->images[image], *viewport->DrawData);
      if (draw.in_flight)
      {
         window->drawn_image = image;
         window->draw = (window->draw + 1) % uint32_t(window->draws.size());
      }
   }
   else if (result < VK_SUCCESS)
      Check("vkAcquireNextImageKHR", result);
}

void PresentPlatformWindow(ImGuiViewport* viewport, void*)
{
   Window* const window = FindWindow(viewport);
   if (!window || !window->drawn_image)
      return;
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   const uint32_t image = *std::exchange(window->drawn_image, std::nullopt);
   const VkPresentInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &window->images[image].rendered,
      .swapchainCount = 1,
      .pSwapchains = &window->swapchain,
      .pImageIndices = &image,
   };
   const VkResult result = [&] {
      const Hooks::Vulkan::QueueCall call(dispatch, state->queue, Hooks::Vulkan::QueueCall::Kind::Present);
      return dispatch.queue_present(state->queue, &info);
   }();
   Draw& draw = window->draws[(window->draw + window->draws.size() - 1) % window->draws.size()]; // Its own
   dispatch.functions.ResetFences(dispatch.device, 1, &draw.presented);
   {
      const Hooks::Vulkan::QueueCall call(dispatch, state->queue); // A present doesn't take turns with a library's threads, a submit has to
      draw.is_presenting = Check("vkQueueSubmit", dispatch.functions.QueueSubmit(state->queue, 0, nullptr, draw.presented));
   }
   if (result == VK_ERROR_OUT_OF_DATE_KHR)
      window->outdated = true;
   else if (result < VK_SUCCESS)
      Check("vkQueuePresentKHR", result);
}
} // namespace

VkResult CreateRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkFormat format, VkAttachmentLoadOp load, VkImageLayout before, VkImageLayout after,
   VkRenderPass& render_pass)
{
   const VkAttachmentDescription attachment = {
      .format = format,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = load,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = before,
      .finalLayout = after,
   };
   const VkAttachmentReference color_attachment = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription subpass = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color_attachment,
   };
   // After the semaphore that the same stage waits for
   const VkSubpassDependency dependency = {
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
   };
   const VkRenderPassCreateInfo render_pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &attachment,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 1,
      .pDependencies = &dependency,
   };
   return dispatch.functions.CreateRenderPass(dispatch.device, &render_pass_info, nullptr, &render_pass);
}

void Create(std::shared_ptr<const Hooks::Vulkan::DeviceDispatch> dispatch, VkQueue queue, uint32_t queue_family)
{
   State& next = state.emplace();
   next.dispatch = std::move(dispatch);
   next.instance = Hooks::Vulkan::FindInstance(next.dispatch->instance);
   next.queue = queue;
   next.queue_family = queue_family;
   if (!next.instance || !next.instance->create_win32_surface || !next.instance->destroy_surface || !next.instance->get_physical_device_surface_support ||
      !next.instance->get_physical_device_surface_capabilities || !next.instance->get_physical_device_surface_formats ||
      !next.instance->get_physical_device_surface_present_modes || !next.dispatch->create_swapchain || !next.dispatch->destroy_swapchain ||
      !next.dispatch->acquire_next_image || !next.dispatch->queue_present)
   {
      next.error = "the game's Vulkan instance or device can't have another window";
      return;
   }
   Check("vkCreateRenderPass", CreateRenderPass(*next.dispatch, FORMAT.format, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, next.render_pass));
}

void SetQueue(VkQueue queue)
{
   if (state)
      state->queue = queue;
}

void CreatePipeline(const VkGraphicsPipelineCreateInfo& imgui_info)
{
   if (!state || state->pipeline != VK_NULL_HANDLE || state->render_pass == VK_NULL_HANDLE)
      return;
   VkGraphicsPipelineCreateInfo info = imgui_info;
   info.renderPass = state->render_pass;
   info.subpass = 0;
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   Check("vkCreateGraphicsPipelines", dispatch.functions.CreateGraphicsPipelines(dispatch.device, VK_NULL_HANDLE, 1, &info, nullptr, &state->pipeline));
}

void SetCallbacks()
{
   ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
   platform_io.Renderer_CreateWindow = &CreatePlatformWindow;
   platform_io.Renderer_DestroyWindow = &DestroyPlatformWindow;
   platform_io.Renderer_SetWindowSize = &SetPlatformWindowSize;
   platform_io.Renderer_RenderWindow = &RenderPlatformWindow;
   platform_io.Renderer_SwapBuffers = &PresentPlatformWindow;
}

const std::string& GetError()
{
   static const std::string none;
   return state ? state->error : none;
}

bool WaitForWork(uint64_t timeout_ns)
{
   if (!state)
      return true;
   DestroyClosed(timeout_ns);
   return state->closed.empty() && std::ranges::all_of(state->windows, [&](auto& entry) { return IsDone(entry.second, timeout_ns); });
}

void Release()
{
   if (!state)
      return;
   const Hooks::Vulkan::DeviceDispatch& dispatch = *state->dispatch;
   for (auto& [viewport, window] : state->windows)
      DestroyWindow(window);
   dispatch.functions.DestroyPipeline(dispatch.device, state->pipeline, nullptr);
   dispatch.functions.DestroyRenderPass(dispatch.device, state->render_pass, nullptr);
   state.reset();
}
} // namespace Windows
} // namespace Vulkan
} // namespace UI
} // namespace Luma
