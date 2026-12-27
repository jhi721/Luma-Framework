#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <string>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"

// For the providers that present through a D3D12 swapchain of their own (XeSS-FG's and Luma's DXGI output): the D3D12 side, and what both devices know
namespace Luma::Effects::FG::Vulkan {
struct D3D12Objects
{
   Microsoft::WRL::ComPtr<IDXGIFactory5> factory; // The system's, whichever dxgi.dll the game has
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
};

// On the card with the LUID. All of them or none.
HRESULT CreateD3D12Objects(const LUID& adapter, const wchar_t* queue_name, D3D12Objects& objects);

// A fence that both devices know
struct SharedFence
{
   Microsoft::WRL::ComPtr<ID3D12Fence> fence;
   Resources::Imports::Vulkan::Semaphore semaphore;
};

// Failures of Vulkan's are logged
HRESULT CreateSharedFence(const std::shared_ptr<Resources::Imports::Vulkan::Owner>& owner, ID3D12Device* device, SharedFence& result);

// A texture that both devices know
struct SharedTexture
{
   Microsoft::WRL::ComPtr<ID3D12Resource> resource; // In COMMON between the uses
   Resources::Imports::Vulkan::AllocatedImage image;
};

// `desc`: Vulkan's image (GetSharedImageDesc). The error when it can't be made.
std::expected<SharedTexture, std::string> CreateSharedTexture(const std::shared_ptr<Resources::Imports::Vulkan::Owner>& owner, ID3D12Device* device, DXGI_FORMAT format,
   const Resources::Imports::Vulkan::ImageDesc& desc, D3D12_RESOURCE_FLAGS flags);

// The whole texture, which is in COMMON before and after
HRESULT CopyToBackBuffer(ID3D12GraphicsCommandList* list, IDXGISwapChain3* swapchain, ID3D12Resource* source);

// Of what DXGI's flip model can present
std::optional<DXGI_COLOR_SPACE_TYPE> FindColorSpace(VkColorSpaceKHR wanted, DXGI_FORMAT format);

struct PresentParameters
{
   UINT sync_interval = 0;
   UINT flags = 0;
   bool can_tear = false; // The swapchain is made for it
};

PresentParameters GetPresentParameters(IDXGIFactory5* factory, VkPresentModeKHR mode);
DXGI_SWAP_CHAIN_DESC1 GetSwapchainDesc(const VkSwapchainCreateInfoKHR& info, DXGI_FORMAT format, const PresentParameters& parameters);
DXGI_HDR_METADATA_HDR10 GetHdr10Metadata(const VkHdrMetadataEXT& metadata);

// DXGI stretches the images to the window and tells nothing
struct WindowSize
{
   // For the swapchain that is made
   void Follow(HWND followed, VkExtent2D images);
   // Whether the game has to be told that the swapchain is out of date
   bool IsOther() const;

   HWND window = nullptr;
   VkExtent2D wanted = {}; // The window's, for which the swapchain is right
   // Of the last swapchain whose window had another size already. Where the two never agree, the game would make swapchains without an end.
   VkExtent2D told_window = {}, told_images = {};
};

bool AreEqual(VkExtent2D left, VkExtent2D right);

// The semaphore and the fence, which can be null, are signaled once the timeline semaphore has the value: in place of the driver's acquire, for one.
// The caller keeps the queue to itself (QueueCall), as SubmitPresent does by itself.
VkResult SubmitWait(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, VkSemaphore timeline, uint64_t value, VkSemaphore semaphore, VkFence fence);
// In place of the driver's present: it waits for the game's semaphores, whatever is shown. `commands` and the fence can be null.
VkResult SubmitPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const VkPresentInfoKHR& present, VkCommandBuffer commands, VkSemaphore timeline, uint64_t value,
   VkFence fence);
} // namespace Luma::Effects::FG::Vulkan
