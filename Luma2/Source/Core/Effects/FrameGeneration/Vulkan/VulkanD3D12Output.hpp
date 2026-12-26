#pragma once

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

// One that both devices know
struct SharedFence
{
   Microsoft::WRL::ComPtr<ID3D12Fence> fence;
   Resources::Imports::Vulkan::Semaphore semaphore;
};

// Failures of Vulkan's are logged
HRESULT CreateSharedFence(const std::shared_ptr<Resources::Imports::Vulkan::Owner>& owner, ID3D12Device* device, SharedFence& result);
Resources::Imports::Vulkan::Handle Share(ID3D12Device* device, ID3D12DeviceChild* object);

D3D12_RESOURCE_BARRIER MakeBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);

struct PresentParameters
{
   UINT sync_interval = 0;
   UINT flags = 0;
   bool can_tear = false; // The swapchain is made for it
};

PresentParameters GetPresentParameters(IDXGIFactory5* factory, VkPresentModeKHR mode);
DXGI_SWAP_CHAIN_DESC1 GetSwapchainDesc(const VkSwapchainCreateInfoKHR& info, DXGI_FORMAT format, const PresentParameters& parameters);
DXGI_HDR_METADATA_HDR10 GetHdr10Metadata(const VkHdrMetadataEXT& metadata);

VkExtent2D GetClientSize(HWND window);
bool AreEqual(VkExtent2D left, VkExtent2D right);

// In place of the driver's acquire: the semaphore and the fence, which can be null, are signaled once the timeline semaphore has the value
VkResult SubmitAcquire(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, VkSemaphore timeline, uint64_t value, VkSemaphore semaphore, VkFence fence);
// In place of the driver's present: it waits for the game's semaphores, whatever is shown. `commands` and the fence can be null.
VkResult SubmitPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const VkPresentInfoKHR& present, VkCommandBuffer commands, VkSemaphore timeline, uint64_t value,
   VkFence fence);
} // namespace Luma::Effects::FG::Vulkan
