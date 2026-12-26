#include "UI/Vulkan/VulkanOverlay.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>
#define IMGUI_IMPL_VULKAN_NO_PROTOTYPES
#include <backends/imgui_impl_vulkan.h>

#include "DeviceData/DeviceData.hpp"
#include "Display/Vulkan/VulkanPresentSemaphores.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Settings/Settings.hpp"
#include "UI/Overlay.hpp"
#include "UI/UIKeys.hpp"
#include "UI/Vulkan/VulkanOverlayShaders.hpp"
#include "UI/Vulkan/VulkanOverlayWindows.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace UI {
namespace Vulkan {
namespace {
constexpr uint32_t MIN_SIZE = 64;
constexpr ULONGLONG HANDOFF_MS = 1000;
constexpr uint64_t PRESENT_WAIT_NS = 2'000'000'000;
// For the last frames of a renderer that another one replaces: a GPU that needs longer gets the next present's too
constexpr uint64_t REPLACE_WAIT_NS = 100'000'000;

struct LoaderContext
{
   VkInstance instance = VK_NULL_HANDLE;
   VkDevice device = VK_NULL_HANDLE;
   PFN_vkGetInstanceProcAddr get_instance_proc_addr = nullptr;
   PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
   PFN_vkAllocateCommandBuffers allocate_command_buffers = nullptr; // Luma's own, for a layer
};

// ImGui's, whose fragment shader is Luma's in an encoding of its own. The frames that drew with one keep it.
struct Pipeline
{
   Pipeline() = default;
   Pipeline(const Pipeline&) = delete;
   Pipeline& operator=(const Pipeline&) = delete;

   ~Pipeline() { destroy(device, handle, nullptr); }

   VkDevice device = VK_NULL_HANDLE;
   PFN_vkDestroyPipeline destroy = nullptr;
   VkPipeline handle = VK_NULL_HANDLE;
};

struct FrameResources
{
   VkImageView image_view = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   VkCommandPool command_pool = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   bool in_flight = false; // Something signals the fence: nothing does after a submit that failed
   std::shared_ptr<const Pipeline> pipeline; // In its last commands
};

// ImGui destroys the buffer of a texture's upload right after its wait, which can be over before the GPU is: it's kept until then
struct Upload
{
   VkFence fence = VK_NULL_HANDLE;
   bool in_flight = false;
   std::vector<VkBuffer> buffers;
   std::vector<VkDeviceMemory> memories;
};

struct RendererState
{
   VkDevice device = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE; // The last one it drew on
   uint32_t queue_family = 0; // Of the command pools, ImGui's too
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   uint32_t width = 0;
   uint32_t height = 0;
   ULONGLONG last_present = 0;
   std::span<const uint32_t> fragment_shader; // Luma's for the swapchain's encoding, empty for ImGui's
   float paper_white = 0.f; // In the pipeline's shader
   std::shared_ptr<const Pipeline> pipeline;

   LoaderContext loader;
   Hooks::Vulkan::DeviceFunctions functions;

   VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
   VkRenderPass render_pass = VK_NULL_HANDLE;
   std::vector<FrameResources> frames;
   Upload upload;
   bool imgui_initialized = false;
   bool detached = false; // As the setting was
   bool frame_built = false; // Its windows are yet to be drawn
};

std::span<const uint32_t> SelectFragmentShader(VkFormat format, VkColorSpaceKHR color_space, std::string_view& encoding_name)
{
   if (color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT)
   {
      encoding_name = "HDR10 PQ";
      return FRAG_HDR10_PQ_SPV;
   }
   if (color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT || format == VK_FORMAT_R16G16B16A16_SFLOAT)
   {
      encoding_name = "scRGB";
      return FRAG_SCRGB_SPV;
   }
   if (Utils::Format::Vulkan::IsSrgb(format))
   {
      encoding_name = "sRGB";
      return FRAG_SRGB_TO_LINEAR_SPV;
   }
   encoding_name = "SDR";
   return {};
}

// Under UI::Lock
std::optional<RendererState> state;

bool IsAttached(VkDevice device, VkSwapchainKHR swapchain)
{
   return state && state->device == device && state->swapchain == swapchain;
}

// Of the ones ImGui loads
bool IsInstanceFunction(std::string_view name)
{
   return name.starts_with("vkGetPhysicalDevice") || name.starts_with("vkEnumerate") || name == "vkDestroySurfaceKHR";
}

bool Wait(FrameResources& frame, uint64_t timeout_ns)
{
   if (frame.in_flight && Hooks::Vulkan::IsOver(state->functions, state->device, frame.fence, timeout_ns))
      frame.in_flight = false;
   return !frame.in_flight;
}

bool IsUploaded(uint64_t timeout_ns)
{
   Upload& upload = state->upload;
   if (upload.in_flight && !Hooks::Vulkan::IsOver(state->functions, state->device, upload.fence, timeout_ns))
      return false;
   upload.in_flight = false;
   for (const VkBuffer buffer : std::exchange(upload.buffers, {}))
      state->functions.DestroyBuffer(state->device, buffer, nullptr);
   for (const VkDeviceMemory memory : std::exchange(upload.memories, {}))
      state->functions.FreeMemory(state->device, memory, nullptr);
   return true;
}

// Whether nothing that the renderer has is in use, after at most that long for each part of it
bool IsIdle(uint64_t timeout_ns)
{
   return std::ranges::all_of(state->frames, [&](FrameResources& frame) { return Wait(frame, timeout_ns); }) && IsUploaded(timeout_ns) && Windows::WaitForWork(timeout_ns);
}

// ImGui submits its textures one by one and waits for each: on the queue of this present, which can be shared
VkResult VKAPI_CALL SubmitForImGui(VkQueue, uint32_t count, const VkSubmitInfo* submits, VkFence)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state->device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   state->functions.ResetFences(state->device, 1, &state->upload.fence);
   const Hooks::Vulkan::QueueCall call(*dispatch, state->queue);
   const VkResult result = state->functions.QueueSubmit(state->queue, count, submits, state->upload.fence);
   state->upload.in_flight = result == VK_SUCCESS;
   return result;
}

// Not for ever: the queue may be waiting for what this thread has yet to do
VkResult VKAPI_CALL WaitForImGui(VkQueue)
{
   return IsUploaded(PRESENT_WAIT_NS) ? VK_SUCCESS : VK_TIMEOUT;
}

void VKAPI_CALL DestroyBufferForImGui(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks*)
{
   if (state->upload.in_flight)
      state->upload.buffers.push_back(buffer);
   else
      state->functions.DestroyBuffer(device, buffer, nullptr);
}

void VKAPI_CALL FreeMemoryForImGui(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks*)
{
   if (state->upload.in_flight)
      state->upload.memories.push_back(memory);
   else
      state->functions.FreeMemory(device, memory, nullptr);
}

// Before anything draws with them, which would upload them itself. False when the GPU takes long: ImGui has one command buffer for all of them.
bool UploadTextures(const ImDrawData& draw_data)
{
   for (ImTextureData* const texture : *draw_data.Textures)
   {
      if (texture->Status == ImTextureStatus_OK)
         continue;
      ImGui_ImplVulkan_UpdateTexture(texture);
      if (state->upload.in_flight)
         return false;
   }
   return true;
}

// With Luma's fragment shader. When it can't be made the last one stays, if there is one.
VkResult VKAPI_CALL CreatePipelineForImGui(VkDevice device, VkPipelineCache cache, uint32_t, const VkGraphicsPipelineCreateInfo* imgui_info,
   const VkAllocationCallbacks* allocator, VkPipeline* created)
{
   Windows::CreatePipeline(*imgui_info);
   const Hooks::Vulkan::DeviceFunctions& functions = state->functions;
   VkGraphicsPipelineCreateInfo info = *imgui_info;
   std::vector<VkPipelineShaderStageCreateInfo> stages(info.pStages, info.pStages + info.stageCount);
   VkShaderModule module = VK_NULL_HANDLE;
   VkResult result = VK_SUCCESS;
   if (!state->fragment_shader.empty())
   {
      std::vector<uint32_t> code(state->fragment_shader.begin(), state->fragment_shader.end());
      std::ranges::replace(code, OVERLAY_PAPER_WHITE_WORD, std::bit_cast<uint32_t>(state->paper_white));
      const VkShaderModuleCreateInfo module_info = {
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size() * sizeof(uint32_t), .pCode = code.data()};
      result = functions.CreateShaderModule(device, &module_info, nullptr, &module);
      std::ranges::find(stages, VK_SHADER_STAGE_FRAGMENT_BIT, &VkPipelineShaderStageCreateInfo::stage)->module = module;
      info.pStages = stages.data();
   }
   VkPipeline handle = VK_NULL_HANDLE;
   if (result == VK_SUCCESS)
      result = functions.CreateGraphicsPipelines(device, cache, 1, &info, allocator, &handle);
   functions.DestroyShaderModule(device, module, nullptr);
   if (result == VK_SUCCESS)
   {
      const auto pipeline = std::make_shared<Pipeline>();
      pipeline->device = device;
      pipeline->destroy = functions.DestroyPipeline;
      pipeline->handle = handle;
      state->pipeline = pipeline;
   }
   *created = state->pipeline ? state->pipeline->handle : VK_NULL_HANDLE;
   return result;
}

// See Pipeline
void VKAPI_CALL DestroyPipelineForImGui(VkDevice, VkPipeline, const VkAllocationCallbacks*)
{
}

PFN_vkVoidFunction LoadVulkanFunction(const char* name, void* user_data)
{
   const auto* ctx = static_cast<const LoaderContext*>(user_data);
   if (!ctx || !name)
      return nullptr;
   if (std::string_view(name) == "vkAllocateCommandBuffers")
      return reinterpret_cast<PFN_vkVoidFunction>(ctx->allocate_command_buffers);
   if (std::string_view(name) == "vkQueueSubmit")
      return reinterpret_cast<PFN_vkVoidFunction>(&SubmitForImGui);
   if (std::string_view(name) == "vkQueueWaitIdle")
      return reinterpret_cast<PFN_vkVoidFunction>(&WaitForImGui);
   if (std::string_view(name) == "vkDestroyBuffer")
      return reinterpret_cast<PFN_vkVoidFunction>(&DestroyBufferForImGui);
   if (std::string_view(name) == "vkFreeMemory")
      return reinterpret_cast<PFN_vkVoidFunction>(&FreeMemoryForImGui);
   if (std::string_view(name) == "vkCreateGraphicsPipelines")
      return reinterpret_cast<PFN_vkVoidFunction>(&CreatePipelineForImGui);
   if (std::string_view(name) == "vkDestroyPipeline")
      return reinterpret_cast<PFN_vkVoidFunction>(&DestroyPipelineForImGui);
   // NVIDIA's driver returns its own instance functions for the device in DOOM (2016), by the exe's name. They don't take the loader's
   // handles: the memory types were garbage.
   if (ctx->device && ctx->get_device_proc_addr && !IsInstanceFunction(name))
   {
      if (PFN_vkVoidFunction fn = ctx->get_device_proc_addr(ctx->device, name))
         return fn;
   }
   return ctx->get_instance_proc_addr ? ctx->get_instance_proc_addr(ctx->instance, name) : nullptr;
}

// ImGui goes on after an error, and may crash on what it didn't get: the log has the reason then
void OnImGuiResult(VkResult result)
{
   if (result < 0)
      Log::Error("UI: a Vulkan call of the overlay failed: {}", int32_t(result));
}

// Once IsIdle says so
void DestroyRenderer()
{
   if (!state)
      return;
   RendererState& current = *state;
   Windows::Release();
   if (current.imgui_initialized)
      ImGui_ImplVulkan_Shutdown();
   for (const FrameResources& frame : current.frames)
   {
      current.functions.DestroyFence(current.device, frame.fence, nullptr);
      current.functions.DestroyCommandPool(current.device, frame.command_pool, nullptr);
      current.functions.DestroyFramebuffer(current.device, frame.framebuffer, nullptr);
      current.functions.DestroyImageView(current.device, frame.image_view, nullptr);
   }
   current.functions.DestroyFence(current.device, current.upload.fence, nullptr);
   current.functions.DestroyRenderPass(current.device, current.render_pass, nullptr);
   current.functions.DestroyDescriptorPool(current.device, current.descriptor_pool, nullptr);
   DetachWindow();
   Log::Info("UI: Vulkan overlay detached from swapchain {}", reinterpret_cast<const void*>(current.swapchain));
   state.reset();
}

uint32_t FindFamily(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue)
{
   const uint32_t family = Hooks::Vulkan::FindQueueFamily(queue);
   if (family != UINT32_MAX)
      return family;
   return dispatch.graphics_queue_family != UINT32_MAX ? dispatch.graphics_queue_family : 0;
}

// After an error the caller destroys what it made
bool InitializeRenderer(const Hooks::Vulkan::DeviceDispatch& dispatch, const Display::Swapchain::Vulkan::SwapchainInfo& swapchain, VkQueue queue)
{
   if (!swapchain.window || !IsWindow(swapchain.window) || swapchain.width < MIN_SIZE || swapchain.height < MIN_SIZE)
      return false;
   if (!dispatch.creation.HasGraphics() || !dispatch.instance || !dispatch.physical_device || !dispatch.device || !dispatch.get_swapchain_images)
      return false;
   const bool detached = WantsDetached();
   if (!AttachWindow(swapchain.window, detached))
      return false;

   RendererState& next = state.emplace();
   next.device = dispatch.device;
   next.swapchain = swapchain.swapchain;
   next.width = swapchain.width;
   next.height = swapchain.height;
   const uint32_t queue_family = FindFamily(dispatch, queue);
   next.queue = queue;
   next.queue_family = queue_family;
   next.loader = {dispatch.instance, dispatch.device, dispatch.get_instance_proc_addr, dispatch.get_device_proc_addr,
      dispatch.functions.AllocateCommandBuffers};
   next.functions = dispatch.functions;
   next.detached = detached;
   if (detached)
      Windows::Create(Hooks::Vulkan::FindDevice(dispatch.device), queue, queue_family);

   uint32_t image_count = 0;
   if (dispatch.get_swapchain_images(dispatch.device, swapchain.swapchain, &image_count, nullptr) != VK_SUCCESS || image_count == 0)
      return false;
   std::vector<VkImage> images(image_count);
   if (dispatch.get_swapchain_images(dispatch.device, swapchain.swapchain, &image_count, images.data()) != VK_SUCCESS)
      return false;

   const VkDescriptorPoolSize pool_sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16}, {VK_DESCRIPTOR_TYPE_SAMPLER, IMGUI_IMPL_VULKAN_MINIMUM_SAMPLER_POOL_SIZE}};
   const VkDescriptorPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
      .maxSets = 16 + IMGUI_IMPL_VULKAN_MINIMUM_SAMPLER_POOL_SIZE,
      .poolSizeCount = uint32_t(std::size(pool_sizes)),
      .pPoolSizes = pool_sizes,
   };
   if (next.functions.CreateDescriptorPool(dispatch.device, &pool_info, nullptr, &next.descriptor_pool) != VK_SUCCESS)
      return false;

   if (Windows::CreateRenderPass(dispatch, swapchain.format, VK_ATTACHMENT_LOAD_OP_LOAD, swapchain.present_layout, swapchain.present_layout, next.render_pass) != VK_SUCCESS)
      return false;

   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (next.functions.CreateFence(dispatch.device, &fence_info, nullptr, &next.upload.fence) != VK_SUCCESS)
      return false;
   next.frames.resize(image_count);
   for (uint32_t i = 0; i < image_count; i++)
   {
      FrameResources& frame = next.frames[i];
      const VkImageViewCreateInfo view_info = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = images[i],
         .viewType = VK_IMAGE_VIEW_TYPE_2D,
         .format = swapchain.format,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      if (next.functions.CreateImageView(dispatch.device, &view_info, nullptr, &frame.image_view) != VK_SUCCESS ||
         Hooks::Vulkan::CreateCommandBuffer(dispatch, queue_family, frame.command_pool, frame.command_buffer) != VK_SUCCESS ||
         next.functions.CreateFence(dispatch.device, &fence_info, nullptr, &frame.fence) != VK_SUCCESS)
         return false;
      const VkFramebufferCreateInfo fb_info = {
         .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
         .renderPass = next.render_pass,
         .attachmentCount = 1,
         .pAttachments = &frame.image_view,
         .width = swapchain.width,
         .height = swapchain.height,
         .layers = 1,
      };
      if (next.functions.CreateFramebuffer(dispatch.device, &fb_info, nullptr, &frame.framebuffer) != VK_SUCCESS)
         return false;
   }

   if (!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_0, &LoadVulkanFunction, &next.loader))
      return false;
   ImGui_ImplVulkan_InitInfo init_info = {};
   init_info.ApiVersion = VK_API_VERSION_1_0;
   init_info.Instance = dispatch.instance;
   init_info.PhysicalDevice = dispatch.physical_device;
   init_info.Device = dispatch.device;
   init_info.QueueFamily = queue_family;
   init_info.Queue = queue;
   init_info.DescriptorPool = next.descriptor_pool;
   init_info.MinImageCount = image_count >= 2 ? 2 : 1;
   init_info.ImageCount = image_count + (detached ? Windows::MAX_DRAWS : 0);
   init_info.CheckVkResultFn = &OnImGuiResult;
   init_info.PipelineInfoMain.RenderPass = next.render_pass;
   init_info.PipelineInfoMain.Subpass = 0;
   init_info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
   std::string_view encoding_name;
   next.fragment_shader = SelectFragmentShader(swapchain.format, swapchain.color_space, encoding_name);
   next.paper_white = Settings::Get(UI::Keys::OVERLAY_HDR_PAPER_WHITE);
   if (!ImGui_ImplVulkan_Init(&init_info))
      return false;
   next.imgui_initialized = true;
   if (detached)
      Windows::SetCallbacks();
   Log::Info("UI: Vulkan overlay attached to swapchain {} ({}x{}, {} images, queue family {}, encoding {}{})",
      reinterpret_cast<const void*>(swapchain.swapchain), swapchain.width, swapchain.height, image_count, queue_family, encoding_name,
      detached ? ", detached" : "");
   return true;
}

// The game is done with what it presented, and so with all that the overlay's work comes after on the queue: it ends. A lost device ends the wait.
void Detach()
{
   IsIdle(UINT64_MAX);
   DestroyRenderer();
}
} // namespace

VkSemaphore DrawOverlay(const Hooks::Vulkan::DeviceDispatch& dispatch, const Display::Swapchain::Vulkan::SwapchainInfo& swapchain, VkQueue queue,
   uint32_t image_index, std::span<const VkSemaphore> wait_semaphores)
{
   Hooks::Scope::Guard scope;
   const auto lock = Lock();
   const ULONGLONG now = GetTickCount64();

   const bool attached = IsAttached(swapchain.device, swapchain.swapchain);
   if (state && !attached && now - state->last_present < HANDOFF_MS)
      return VK_NULL_HANDLE;
   // Another family needs other command pools, and has no right to ImGui's textures
   if (!attached || state->detached != WantsDetached() || (state->queue_family != FindFamily(dispatch, queue) && BeginPresent()))
   {
      if (state && !IsIdle(REPLACE_WAIT_NS))
         return VK_NULL_HANDLE;
      DestroyRenderer();
      if (!InitializeRenderer(dispatch, swapchain, queue))
      {
         DestroyRenderer();
         return VK_NULL_HANDLE;
      }
   }
   state->last_present = now;

   if (!BeginPresent() || image_index >= state->frames.size() || !IsUploaded(0))
      return VK_NULL_HANDLE;
   // The work on two queues has no order
   if (state->queue != queue)
   {
      if (!IsIdle(PRESENT_WAIT_NS))
         return VK_NULL_HANDLE;
      state->queue = queue;
      Windows::SetQueue(queue);
   }

   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   FrameResources& frame = state->frames[image_index];
   using Display::Swapchain::Vulkan::PresentWork;
   const VkSemaphore render_finished = Display::Swapchain::Vulkan::GetPresentSemaphore(dispatch, swapchain.swapchain, PresentWork::Overlay, image_index);
   if (!render_finished || !Wait(frame, PRESENT_WAIT_NS))
      return VK_NULL_HANDLE;

   // Its slider is live: only the pipeline is made again, the window that's being used stays
   const float paper_white = Settings::Get(UI::Keys::OVERLAY_HDR_PAPER_WHITE);
   if (std::exchange(state->paper_white, paper_white) != paper_white && std::ranges::contains(state->fragment_shader, OVERLAY_PAPER_WHITE_WORD))
   {
      const ImGui_ImplVulkan_PipelineInfo info = {.RenderPass = state->render_pass, .MSAASamples = VK_SAMPLE_COUNT_1_BIT};
      ImGui_ImplVulkan_CreateMainPipeline(&info);
   }
   frame.pipeline = state->pipeline;

   ImGui_ImplVulkan_NewFrame();
   BuildFrame({state->width, state->height}, Api::Vulkan, Devices::Find(state->device));
   state->frame_built = UploadTextures(*ImGui::GetDrawData());
   if (!state->frame_built)
   {
      EndFrame();
      return VK_NULL_HANDLE;
   }
   if (IsDetached() && ImGui::GetDrawData()->TotalVtxCount == 0)
   {
      EndFrame();
      return VK_NULL_HANDLE;
   }

   const VkCommandBufferBeginInfo begin_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   if (functions.BeginCommandBuffer(frame.command_buffer, &begin_info) != VK_SUCCESS)
      return VK_NULL_HANDLE;

   const VkRenderPassBeginInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = state->render_pass,
      .framebuffer = frame.framebuffer,
      .renderArea = {{0, 0}, {state->width, state->height}},
   };
   functions.CmdBeginRenderPass(frame.command_buffer, &pass_info, VK_SUBPASS_CONTENTS_INLINE);
   ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), frame.command_buffer);
   functions.CmdEndRenderPass(frame.command_buffer);
   if (functions.EndCommandBuffer(frame.command_buffer) != VK_SUCCESS)
      return VK_NULL_HANDLE;

   functions.ResetFences(state->device, 1, &frame.fence);
   if (Hooks::Vulkan::Submit(dispatch, queue, frame.command_buffer, wait_semaphores, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, render_finished, frame.fence) !=
      VK_SUCCESS)
   {
      Log::Warning("UI: Vulkan overlay vkQueueSubmit failed");
      return VK_NULL_HANDLE;
   }

   frame.in_flight = true;

   EndFrame();
   return render_finished;
}

void RenderDetachedOverlay(VkDevice device, std::span<const VkSwapchainKHR> swapchains)
{
   Hooks::Scope::Guard scope;
   const auto lock = Lock();
   if (!state || !state->detached || state->device != device || !std::ranges::contains(swapchains, state->swapchain) || !std::exchange(state->frame_built, false))
      return;
   if (Windows::GetError().empty())
      RenderPlatformWindows();
   if (const std::string& error = Windows::GetError(); !error.empty())
   {
      // The setting tells what is on screen, and turned on again it's another try
      Log::Warning("UI: the overlay goes back to the game's window, {}", error);
      Settings::Set(UI::Keys::OVERLAY_DETACHED, false);
   }
}

bool WaitForWork(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns)
{
   Hooks::Scope::Guard scope;
   const auto lock = Lock();
   return !IsAttached(device, swapchain) || IsIdle(timeout_ns);
}

void DetachFromSwapchain(VkDevice device, VkSwapchainKHR swapchain)
{
   Hooks::Scope::Guard scope;
   const auto lock = Lock();
   if (IsAttached(device, swapchain))
      Detach();
}

void DetachFromDevice(VkDevice device)
{
   Hooks::Scope::Guard scope;
   const auto lock = Lock();
   if (state && state->device == device)
      Detach();
}

VkSwapchainKHR GetSwapchain()
{
   const auto lock = Lock();
   return state ? state->swapchain : VK_NULL_HANDLE;
}
} // namespace Vulkan
} // namespace UI
} // namespace Luma
