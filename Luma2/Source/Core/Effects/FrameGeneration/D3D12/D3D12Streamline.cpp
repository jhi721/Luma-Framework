#include "Effects/FrameGeneration/D3D12/D3D12Streamline.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <mutex>

#include "Effects/SuperResolution/NgxUsers.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Streamline {
namespace {
// Taken after the FG session lock. Streamline owns a single process-wide device binding.
std::mutex mutex;
const ID3D12Device* bound_device = nullptr; // Only compared
bool failed = false;

template <typename T>
ComPtr<T> Upgrade(ComPtr<T> object)
{
   void* proxy = object.Detach();
   const sl::Result result = FG::Streamline::GetApi().upgrade(&proxy);
   object.Attach(static_cast<T*>(proxy));
   return result == sl::Result::eOk ? std::move(object) : nullptr;
}
} // namespace

bool Start(ID3D12Device* device)
{
   std::scoped_lock lock(mutex);
   if (bound_device)
   {
      if (device == bound_device)
         return true;
      Log::Warning("FG Streamline: already bound to another device");
      return false;
   }
   if (failed || !FG::Streamline::Initialize(sl::RenderAPI::eD3D12))
      return false;
   Hooks::Scope::Guard scope;
   failed = true;
   LUID luid = device->GetAdapterLuid();
   sl::AdapterInfo adapter;
   adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
   adapter.deviceLUIDSizeInBytes = sizeof(luid);
   if (FG::Streamline::GetAdapterSupport(adapter) != sl::Result::eOk)
      return false;
   {
      // Streamline starts NGX for DLSS-G and keeps it, as it stays initialized: from here on neither the game nor Luma's DLSS may shut it down
      std::scoped_lock ngx_lock(SR::NgxUsers::d3d12.mutex);
      if (const sl::Result result = FG::Streamline::GetApi().set_device(device); result != sl::Result::eOk)
      {
         Log::Warning("FG Streamline: slSetD3DDevice failed ({})", int(result));
         return false;
      }
      SR::NgxUsers::d3d12.count++;
   }
   FG::Streamline::IgnoreModules();
   failed = false;
   bound_device = device;
   return true;
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(const SwapchainRequest& request)
{
   // The factory must see creation. Calling DXGI's original would skip DLSS-G's swapchain allocation.
   ComPtr<IDXGIFactory2> factory = Upgrade(ComPtr<IDXGIFactory2>(request.factory));
   if (!factory)
      return std::unexpected(E_NOINTERFACE);
   ComPtr<IDXGISwapChain1> swapchain;
   const HRESULT result = factory->CreateSwapChainForHwnd(request.queue, request.window, request.desc, request.fullscreen_desc, request.output, &swapchain);
   if (FAILED(result))
      return std::unexpected(result);
   // The upgraded factory returned Streamline's swapchain proxy.
   return swapchain;
}
} // namespace Streamline
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
