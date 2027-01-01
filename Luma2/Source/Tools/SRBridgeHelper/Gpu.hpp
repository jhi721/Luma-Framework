#pragma once

#include <algorithm>
#include <cstdint>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

// The helper's D3D12 device with a queue of its own. One command list at a time is recorded, `LISTS` of them can be on the GPU.
template <D3D12_COMMAND_LIST_TYPE TYPE, D3D12_COMMAND_QUEUE_PRIORITY PRIORITY, uint32_t LISTS>
struct HelperGpu
{
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
   Microsoft::WRL::ComPtr<ID3D12Fence> fence;
   Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocators[LISTS];
   Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
   uint64_t value = 0;

   bool Init(const LUID& luid, D3D_FEATURE_LEVEL level)
   {
      constexpr D3D12_COMMAND_QUEUE_DESC QUEUE_DESC = {.Type = TYPE, .Priority = PRIORITY};
      Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
      Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
         FAILED(D3D12CreateDevice(adapter.Get(), level, IID_PPV_ARGS(&device))) ||
         FAILED(device->CreateCommandQueue(&QUEUE_DESC, IID_PPV_ARGS(&queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
         return false;
      for (Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         if (FAILED(device->CreateCommandAllocator(TYPE, IID_PPV_ARGS(&allocator))))
            return false;
      return SUCCEEDED(device->CreateCommandList(0, TYPE, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close());
   }

   void Wait(uint64_t wanted) const
   {
      if (fence->GetCompletedValue() < wanted)
         fence->SetEventOnCompletion(wanted, nullptr); // Returns once it's reached
   }

   ID3D12GraphicsCommandList* Open()
   {
      Wait(value + 1 - std::min(value + 1, uint64_t(LISTS)));
      ID3D12CommandAllocator* const allocator = allocators[value % LISTS].Get();
      return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator, nullptr)) ? list.Get() : nullptr;
   }

   bool Execute()
   {
      if (FAILED(list->Close()))
         return false;
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      return SUCCEEDED(queue->Signal(fence.Get(), ++value));
   }
};
