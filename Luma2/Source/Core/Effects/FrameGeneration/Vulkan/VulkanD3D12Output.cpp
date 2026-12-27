#include "Effects/FrameGeneration/Vulkan/VulkanD3D12Output.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <utility>
#include <vector>

#include "Hooks/HookManager.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"

namespace Luma::Effects::FG::Vulkan {
namespace Imports = Resources::Imports::Vulkan;
using Microsoft::WRL::ComPtr;

namespace {
// By its full path: with DXVK's dxgi.dll in the process its name gives that one, LOAD_LIBRARY_SEARCH_SYSTEM32 too. XeSS-FG's and XeLL's own imports are
// DXVK's then, but the swapchain comes from this factory.
HRESULT CreateSystemFactory(ComPtr<IDXGIFactory5>& factory)
{
   const HMODULE module = LoadLibraryW(System::Modules::GetSystemPath(L"dxgi.dll").c_str());
   const auto create = module ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(module, "CreateDXGIFactory1")) : nullptr;
   return create ? create(IID_PPV_ARGS(&factory)) : E_NOINTERFACE;
}

VkExtent2D GetClientSize(HWND window)
{
   RECT rect = {};
   GetClientRect(window, &rect);
   return {uint32_t(rect.right), uint32_t(rect.bottom)};
}

Imports::Handle Share(ID3D12Device* device, ID3D12DeviceChild* object)
{
   HANDLE handle = nullptr;
   device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &handle);
   return Imports::Handle(handle);
}
} // namespace

HRESULT CreateD3D12Objects(const LUID& adapter, const wchar_t* queue_name, D3D12Objects& objects)
{
   D3D12Objects made;
   ComPtr<IDXGIAdapter1> found;
   HRESULT result = CreateSystemFactory(made.factory);
   if (SUCCEEDED(result))
      result = made.factory->EnumAdapterByLuid(adapter, IID_PPV_ARGS(&found));
   if (SUCCEEDED(result))
      result = Hooks::CreateInteropDevice(found.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&made.device));
   constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
   if (SUCCEEDED(result))
      result = made.device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&made.queue));
   if (FAILED(result))
      return result;
   made.queue->SetName(queue_name);
   objects = std::move(made);
   return S_OK;
}

HRESULT CreateSharedFence(const std::shared_ptr<Imports::Owner>& owner, ID3D12Device* device, SharedFence& result)
{
   if (const HRESULT created = device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&result.fence)); FAILED(created))
      return created;
   auto semaphore = Imports::ImportFence(owner, Share(device, result.fence.Get()));
   if (!semaphore)
   {
      Log::Error("Vulkan: D3D12's fence couldn't be imported ({}, {})", semaphore.error().step, int32_t(semaphore.error().result));
      return E_FAIL;
   }
   result.semaphore = std::move(*semaphore);
   return S_OK;
}

std::expected<SharedTexture, std::string> CreateSharedTexture(
   const std::shared_ptr<Imports::Owner>& owner, ID3D12Device* device, DXGI_FORMAT format, const Imports::ImageDesc& desc, D3D12_RESOURCE_FLAGS flags)
{
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC texture = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      .Width = desc.extent.width,
      .Height = desc.extent.height,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .Format = format,
      .SampleDesc = {.Count = 1},
      .Flags = flags};
   SharedTexture result;
   if (const HRESULT created = device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_SHARED, &texture, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&result.resource));
      FAILED(created))
      return std::unexpected(std::format("D3D12 refused a shared {}x{} texture (format {}, 0x{:08X})", desc.extent.width, desc.extent.height, int(format), uint32_t(created)));
   auto image = Imports::ImportImage(owner, Share(device, result.resource.Get()), desc);
   if (!image)
   {
      return std::unexpected(std::format("a shared {}x{} texture couldn't be imported (format {}, {}, {})", desc.extent.width, desc.extent.height, int(format), image.error().step,
         int32_t(image.error().result)));
   }
   result.image = std::move(*image);
   return result;
}

HRESULT CopyToBackBuffer(ID3D12GraphicsCommandList* list, IDXGISwapChain3* swapchain, ID3D12Resource* source)
{
   ComPtr<ID3D12Resource> buffer;
   if (const HRESULT result = swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)); FAILED(result))
      return result;
   D3D12_RESOURCE_BARRIER barriers[] = {
      {.Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}},
      {.Transition = {buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST}},
   };
   list->ResourceBarrier(UINT(std::size(barriers)), barriers);
   list->CopyResource(buffer.Get(), source);
   for (D3D12_RESOURCE_BARRIER& barrier : barriers)
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   list->ResourceBarrier(UINT(std::size(barriers)), barriers);
   return S_OK;
}

std::optional<DXGI_COLOR_SPACE_TYPE> FindColorSpace(VkColorSpaceKHR wanted, DXGI_FORMAT format)
{
   constexpr std::array SDR_FORMATS = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM};
   if (wanted == VK_COLOR_SPACE_HDR10_ST2084_EXT && format == DXGI_FORMAT_R10G10B10A2_UNORM)
      return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
   if (wanted == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && format == DXGI_FORMAT_R16G16B16A16_FLOAT)
      return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
   if (wanted == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && std::ranges::contains(SDR_FORMATS, format))
      return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
   return std::nullopt;
}

PresentParameters GetPresentParameters(IDXGIFactory5* factory, VkPresentModeKHR mode)
{
   BOOL can_tear = FALSE;
   factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &can_tear, sizeof(can_tear));
   return {
      .sync_interval = mode == VK_PRESENT_MODE_FIFO_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? 1u : 0u,
      .flags = mode == VK_PRESENT_MODE_IMMEDIATE_KHR && can_tear ? UINT(DXGI_PRESENT_ALLOW_TEARING) : 0u,
      .can_tear = can_tear != FALSE,
   };
}

DXGI_SWAP_CHAIN_DESC1 GetSwapchainDesc(const VkSwapchainCreateInfoKHR& info, DXGI_FORMAT format, const PresentParameters& parameters)
{
   return {.Width = info.imageExtent.width,
      .Height = info.imageExtent.height,
      .Format = format,
      .SampleDesc = {.Count = 1},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
      .BufferCount = std::clamp(info.minImageCount, 2u, uint32_t(DXGI_MAX_SWAP_CHAIN_BUFFERS)),
      .Scaling = DXGI_SCALING_STRETCH,
      .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
      .AlphaMode = DXGI_ALPHA_MODE_IGNORE,
      .Flags = parameters.can_tear ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u};
}

DXGI_HDR_METADATA_HDR10 GetHdr10Metadata(const VkHdrMetadataEXT& metadata)
{
   const auto get_chromaticity = [](float value) { return UINT16(std::clamp(value, 0.f, 1.f) * 50000.f + 0.5f); };
   const auto get_nits = [](float value, float scale, float max) { return std::clamp(value, 0.f, max) * scale + 0.5f; };
   return {
      .RedPrimary = {get_chromaticity(metadata.displayPrimaryRed.x), get_chromaticity(metadata.displayPrimaryRed.y)},
      .GreenPrimary = {get_chromaticity(metadata.displayPrimaryGreen.x), get_chromaticity(metadata.displayPrimaryGreen.y)},
      .BluePrimary = {get_chromaticity(metadata.displayPrimaryBlue.x), get_chromaticity(metadata.displayPrimaryBlue.y)},
      .WhitePoint = {get_chromaticity(metadata.whitePoint.x), get_chromaticity(metadata.whitePoint.y)},
      .MaxMasteringLuminance = UINT(get_nits(metadata.maxLuminance, 1.f, 10000.f)),
      .MinMasteringLuminance = UINT(get_nits(metadata.minLuminance, 10000.f, 6.f)), // In 0.0001 nits
      .MaxContentLightLevel = UINT16(get_nits(metadata.maxContentLightLevel, 1.f, 10000.f)),
      .MaxFrameAverageLightLevel = UINT16(get_nits(metadata.maxFrameAverageLightLevel, 1.f, 10000.f)),
   };
}

void WindowSize::Follow(HWND followed, VkExtent2D images)
{
   window = followed;
   const VkExtent2D now = GetClientSize(window);
   const bool is_told = AreEqual(now, told_window) && AreEqual(images, told_images);
   wanted = is_told ? now : images;
   told_window = now;
   told_images = images;
}

bool WindowSize::IsOther() const
{
   return !AreEqual(GetClientSize(window), wanted);
}

bool AreEqual(VkExtent2D left, VkExtent2D right)
{
   return left.width == right.width && left.height == right.height;
}

VkResult SubmitWait(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, VkSemaphore timeline, uint64_t value, VkSemaphore semaphore, VkFence fence)
{
   const VkTimelineSemaphoreSubmitInfo values = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value};
   constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &values,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &timeline,
      .pWaitDstStageMask = &STAGE,
      .signalSemaphoreCount = semaphore ? 1u : 0u,
      .pSignalSemaphores = &semaphore};
   return dispatch.functions.QueueSubmit(queue, 1, &submit, fence);
}

VkResult SubmitPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const VkPresentInfoKHR& present, VkCommandBuffer commands, VkSemaphore timeline, uint64_t value,
   VkFence fence)
{
   const VkTimelineSemaphoreSubmitInfo values = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &value};
   const std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &values,
      .waitSemaphoreCount = present.waitSemaphoreCount,
      .pWaitSemaphores = present.pWaitSemaphores,
      .pWaitDstStageMask = stages.data(),
      .commandBufferCount = commands ? 1u : 0u,
      .pCommandBuffers = &commands,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &timeline};
   const Hooks::Vulkan::QueueCall call(dispatch, queue);
   return dispatch.functions.QueueSubmit(queue, 1, &submit, fence);
}
} // namespace Luma::Effects::FG::Vulkan
