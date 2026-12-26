#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

namespace Luma {
namespace Display {
namespace D3D11 {
namespace D3D12Interop {
constexpr size_t COMMAND_ALLOCATORS_COUNT = 4;

enum class TextureSlot : size_t
{
   Color = 0,
   Depth,
   MotionVectors,
   Exposure,
   Reactive,
   Transparency,
   Output,
   FgHudless,
   FgUi,
   FgBackBuffer,
   Count,
};

// Luma's allocator's (Resources::Allocator::D3D11, Sharing::D3D12), under the slot's key: a replaced one's D3D12 side goes once the
// interop's fence passes the work that may use it
struct SharedTexture
{
   Microsoft::WRL::ComPtr<ID3D11Texture2D> resource_11;
   Microsoft::WRL::ComPtr<ID3D12Resource> resource_12;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav_11;
   UINT width = 0;
   UINT height = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

struct Context
{
   bool initialized = false;
   Microsoft::WRL::ComPtr<ID3D11Device> device_11;
   Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
   DXGI_ADAPTER_DESC adapter_desc = {};
   Microsoft::WRL::ComPtr<ID3D12Device> device_12;
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> command_queue;
   std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, COMMAND_ALLOCATORS_COUNT> command_allocators;
   std::array<UINT64, COMMAND_ALLOCATORS_COUNT> command_allocators_fence_values = {};
   size_t command_allocator_index = 0;
   Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list;

   Microsoft::WRL::ComPtr<ID3D12Fence> fence_12;
   Microsoft::WRL::ComPtr<ID3D11Fence> fence_11;
   UINT64 fence_value = 0;
   HANDLE fence_event = nullptr;

   std::array<SharedTexture, size_t(TextureSlot::Count)> textures;
   uint32_t logged_allocations = 0;

   Microsoft::WRL::ComPtr<ID3D11Resource> depth_source;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depth_source_srv;

   uint32_t logged_errors = 0;
   bool poisoned = false;
   bool depth_already_converted = false;
   bool waits_for_shader = false; // The depth's copy still compiles: no failure
};

// Borrowed, per-device context shared by SR and FG; released with the device.
Context* GetOrCreate(ID3D11Device* device);
Context* Find(ID3D11Device* device);
void Release(ID3D11Device* device);

bool Init(Context& context, ID3D11Device* device, IDXGIAdapter* adapter = nullptr);
bool WaitForIdle(Context& context);
// Whether the GPU is done with the work up to `fence_value`, without a wait. False on a lost device.
bool HasPassed(const Context& context, UINT64 fence_value);
void Deinit(Context& context);

bool UpdateSharedTextureFrom(Context& context, SharedTexture& texture, ID3D11Resource* source, bool is_depth = false, bool unordered_access = false);
// The slots' textures go, their D3D12 sides once the GPU is done with them. The next copy into a slot makes its texture again.
void ReleaseTextures(Context& context, std::span<const TextureSlot> slots);
// Prepares and copies an SR input slot (Color through Transparency). Depth is converted to R32_FLOAT, preserving context bindings.
bool CopyInput(Context& context, TextureSlot slot, ID3D11DeviceContext* device_context, ID3D11Resource* source);

ID3D12GraphicsCommandList* BeginCommandList(Context& context, ID3D11DeviceContext* device_context);
bool ExecuteCommandList(Context& context, ID3D11DeviceContext* device_context);
HRESULT CheckDevice(Context& context);
// Queue the next DX11 writer behind all reads enqueued by the visible Present.
HRESULT FinishPresent(Context& context);
bool DrainPresentQueue(Context& context);
} // namespace D3D12Interop
} // namespace D3D11
} // namespace Display
} // namespace Luma
