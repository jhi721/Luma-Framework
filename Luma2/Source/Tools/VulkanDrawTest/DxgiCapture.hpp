#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "PresentLayer.hpp"

// What PresentLayer.dll does for the driver's swapchains, for those of the system's DXGI with a D3D12 queue: XeSS-FG's. Its methods are replaced in
// the vtables of dxgi.dll's classes, under the SDK's own swapchain, whose generated images come through there too.
namespace DxgiCapture {
using Microsoft::WRL::ComPtr;

struct Kept
{
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   std::vector<uint32_t> pixels;
   int64_t returned = 0;
   int64_t done = 0; // The GPU, when probing
};

struct Swapchain
{
   ID3D12CommandQueue* queue = nullptr; // The swapchain has a reference
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
   bool can_be_lost = false;
};

enum class Outcome : uint8_t
{
   Real,
   Occluded, // Presented, and told that nobody sees it
   Lost, // Not presented, and told that the device is removed. The device goes on: nothing is asked of the GPU. Only for the swapchains there are.
};

using CreateForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT);
using Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using SetColorSpace = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);

inline std::mutex mutex; // Of these
inline std::map<IDXGISwapChain1*, Swapchain> swapchains;
inline uint32_t wanted = 0, wanted_width = 0;
inline std::vector<Kept> kept;
inline std::atomic<uint32_t> probes = 0; // Not done yet

inline std::atomic<Outcome> outcome = Outcome::Real;
inline std::atomic<uint32_t> presents = 0;
inline CreateForHwnd create_for_hwnd = nullptr;
inline Present present = nullptr;
inline Present1 present1 = nullptr;
inline SetColorSpace set_color_space = nullptr;
inline thread_local bool is_inside = false; // DXGI's own calls of these

template <typename Function>
void Replace(IUnknown* object, size_t slot, Function replacement, Function& original)
{
   void** const entry = *reinterpret_cast<void***>(object) + slot;
   if (*entry == reinterpret_cast<void*>(replacement))
      return;
   original = reinterpret_cast<Function>(*entry);
   DWORD protection = 0;
   VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &protection);
   *entry = reinterpret_cast<void*>(replacement);
   VirtualProtect(entry, sizeof(void*), protection, &protection);
}

// The back buffer that is presented next, read before that
inline bool Read(IDXGISwapChain1* swapchain, const Swapchain& state, Kept& result, size_t slot)
{
   const bool probing = IsProbing();
   ComPtr<IDXGISwapChain3> swapchain3;
   ComPtr<ID3D12Resource> buffer, readback;
   ComPtr<ID3D12Device> device_12;
   if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swapchain3))) || FAILED(swapchain->GetBuffer(swapchain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) || FAILED(state.queue->GetDevice(IID_PPV_ARGS(&device_12))))
      return false;
   const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
   switch (desc.Format)
   {
   case DXGI_FORMAT_B8G8R8A8_UNORM: result.format = VK_FORMAT_B8G8R8A8_UNORM; break;
   case DXGI_FORMAT_R8G8B8A8_UNORM: result.format = VK_FORMAT_R8G8B8A8_UNORM; break;
   case DXGI_FORMAT_R10G10B10A2_UNORM: result.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32; break;
   default: return false;
   }
   result.extent = {uint32_t(desc.Width), desc.Height};
   // One that Vulkan has no name for here isn't among the wanted ones
   result.color_space = state.color_space == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? VK_COLOR_SPACE_SRGB_NONLINEAR_KHR : state.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? VK_COLOR_SPACE_HDR10_ST2084_EXT
                                                                                                                                                                                           : VK_COLOR_SPACE_MAX_ENUM_KHR;
   D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
   UINT64 size = 0;
   device_12->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &size);
   if (probing)
   {
      footprint.Footprint.Width = footprint.Footprint.Height = 1;
      footprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
      size = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
   }
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_READBACK};
   const D3D12_RESOURCE_DESC readback_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   const D3D12_COMMAND_LIST_TYPE type = state.queue->GetDesc().Type;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> fence;
   if (FAILED(device_12->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &readback_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
      FAILED(device_12->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) || FAILED(device_12->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
      FAILED(device_12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
      return false;
   D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE}};
   list->ResourceBarrier(1, &barrier);
   const D3D12_TEXTURE_COPY_LOCATION target = {.pResource = readback.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprint};
   const D3D12_TEXTURE_COPY_LOCATION source = {.pResource = buffer.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   constexpr D3D12_BOX TEXEL = {PROBE_TEXEL, PROBE_TEXEL, 0, PROBE_TEXEL + 1, PROBE_TEXEL + 1, 1};
   list->CopyTextureRegion(&target, 0, 0, 0, &source, probing ? &TEXEL : nullptr);
   std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   list->ResourceBarrier(1, &barrier);
   if (FAILED(list->Close()))
      return false;
   ID3D12CommandList* const lists[] = {list.Get()};
   state.queue->ExecuteCommandLists(1, lists);
   state.queue->Signal(fence.Get(), 1);
   if (probing)
   {
      result.pixels.resize(size_t(result.extent.width) * (PROBE_TEXEL + 1));
      probes++;
      std::thread([=] { // With references to what the GPU uses
         const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
         fence->SetEventOnCompletion(1, event);
         const bool done = WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
         const int64_t time = GetMicroseconds();
         CloseHandle(event);
         void* data = nullptr;
         while (done) // Until its present has returned
         {
            {
               const std::scoped_lock lock(mutex);
               if (slot < kept.size())
               {
                  if (SUCCEEDED(readback->Map(0, nullptr, &data)))
                     kept[slot].pixels[size_t(kept[slot].extent.width) * PROBE_TEXEL + PROBE_TEXEL] = *static_cast<const uint32_t*>(data);
                  kept[slot].done = time;
                  break;
               }
            }
            if (GetMicroseconds() - time > 1'000'000)
               break;
            Sleep(1);
         }
         (void)allocator, (void)list;
         probes--;
      })
         .detach();
      return true;
   }
   const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   fence->SetEventOnCompletion(1, event);
   const bool done = WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
   CloseHandle(event);
   if (!done || device_12->GetDeviceRemovedReason() != S_OK)
   {
      // What the GPU may still use stays
      std::printf("FAILED: DxgiCapture, the D3D12 device didn't end a copy (0x%08X)\n", unsigned(device_12->GetDeviceRemovedReason()));
      std::fflush(stdout);
      TerminateProcess(GetCurrentProcess(), 1);
   }
   void* data = nullptr;
   if (FAILED(readback->Map(0, nullptr, &data)))
      return false;
   result.pixels.resize(size_t(result.extent.width) * result.extent.height);
   for (uint32_t y = 0; y < result.extent.height; y++)
      std::memcpy(result.pixels.data() + size_t(y) * result.extent.width, static_cast<const std::byte*>(data) + size_t(y) * footprint.Footprint.RowPitch, size_t(result.extent.width) * sizeof(uint32_t));
   constexpr D3D12_RANGE NOTHING = {};
   readback->Unmap(0, &NOTHING);
   return true;
}

template <typename Call>
HRESULT OnPresent(IDXGISwapChain1* swapchain, UINT flags, const Call& call)
{
   if (is_inside || (flags & DXGI_PRESENT_TEST))
      return call();
   Swapchain state;
   bool is_wanted = false;
   size_t slot = 0;
   {
      const std::scoped_lock lock(mutex);
      const auto found = swapchains.find(swapchain);
      if (found == swapchains.end())
         return call();
      state = found->second;
      DXGI_SWAP_CHAIN_DESC1 desc = {};
      swapchain->GetDesc1(&desc);
      slot = kept.size();
      is_wanted = slot < wanted && desc.Width == wanted_width;
   }
   const Outcome wanted_outcome = outcome;
   if (wanted_outcome == Outcome::Lost && state.can_be_lost) // The driver may present the one after it through DXGI too
      return DXGI_ERROR_DEVICE_REMOVED;
   is_inside = true;
   Kept image;
   const bool has_image = is_wanted && Read(swapchain, state, image, slot);
   HRESULT result = call();
   is_inside = false;
   ++presents;
   if (has_image && SUCCEEDED(result))
   {
      image.returned = GetMicroseconds();
      const std::scoped_lock lock(mutex);
      if (kept.size() < wanted)
         kept.push_back(std::move(image));
   }
   return wanted_outcome == Outcome::Occluded && SUCCEEDED(result) ? DXGI_STATUS_OCCLUDED : result;
}

inline HRESULT STDMETHODCALLTYPE OnPresent0(IDXGISwapChain1* swapchain, UINT interval, UINT flags)
{
   return OnPresent(swapchain, flags, [&] { return present(swapchain, interval, flags); });
}

inline HRESULT STDMETHODCALLTYPE OnPresent1(IDXGISwapChain1* swapchain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters)
{
   return OnPresent(swapchain, flags, [&] { return present1(swapchain, interval, flags, parameters); });
}

inline HRESULT STDMETHODCALLTYPE OnSetColorSpace(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space)
{
   const HRESULT result = set_color_space(swapchain, color_space);
   const std::scoped_lock lock(mutex);
   if (const auto found = swapchains.find(swapchain); found != swapchains.end() && SUCCEEDED(result))
      found->second.color_space = color_space;
   return result;
}

inline HRESULT STDMETHODCALLTYPE OnCreateForHwnd(IDXGIFactory2* factory, IUnknown* presenter, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swapchain)
{
   const HRESULT result = create_for_hwnd(factory, presenter, window, desc, fullscreen, output, swapchain);
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<IDXGISwapChain3> swapchain3;
   if (FAILED(result) || !swapchain || FAILED(presenter->QueryInterface(IID_PPV_ARGS(&queue))) || FAILED((*swapchain)->QueryInterface(IID_PPV_ARGS(&swapchain3))))
      return result;
   const std::scoped_lock lock(mutex);
   // The slots of IDXGISwapChain::Present, IDXGISwapChain1::Present1 and IDXGISwapChain3::SetColorSpace1
   Replace(swapchain3.Get(), 8, &OnPresent0, present);
   Replace(swapchain3.Get(), 22, &OnPresent1, present1);
   Replace(swapchain3.Get(), 38, &OnSetColorSpace, set_color_space);
   swapchains[swapchain3.Get()] = {.queue = queue.Get()}; // Also in place of one that is gone, whose address it has
   return result;
}

// Before the first swapchain. The error, or null.
inline const char* Install()
{
   wchar_t path[MAX_PATH] = L"";
   GetSystemDirectoryW(path, MAX_PATH);
   const HMODULE dxgi = LoadLibraryW((std::wstring(path) + L"\\dxgi.dll").c_str()); // By its path: DXVK has one too
   const auto create = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
   ComPtr<IDXGIFactory2> factory;
   if (!create || FAILED(create(IID_PPV_ARGS(&factory))))
      return "the system's DXGI factory";
   Replace(factory.Get(), 15, &OnCreateForHwnd, create_for_hwnd); // IDXGIFactory2::CreateSwapChainForHwnd's
   return nullptr;
}

inline void LoseDevice()
{
   const std::scoped_lock lock(mutex);
   for (auto& [swapchain, state] : swapchains)
      state.can_be_lost = true;
   outcome = Outcome::Lost;
}

// As the layer's
inline void Capture(uint32_t count, uint32_t width)
{
   while (probes != 0)
      Sleep(1);
   const std::scoped_lock lock(mutex);
   kept.clear();
   wanted = count;
   wanted_width = width;
}

inline bool GetPresented(uint32_t index, PresentedImage* image)
{
   while (probes != 0)
      Sleep(1);
   const std::scoped_lock lock(mutex);
   if (index >= kept.size())
      return false;
   const Kept& found = kept[index];
   *image = {.extent = found.extent, .format = found.format, .color_space = found.color_space, .pixels = found.pixels.data(), .returned = std::max(found.returned, found.done)};
   return true;
}
} // namespace DxgiCapture
