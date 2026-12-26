#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "Effects/SuperResolution/D3D11/D3D11Providers.hpp"
#include "Effects/SuperResolution/SRBridgeProtocol.hpp"
#include "Log/Log.hpp"
#include "Log/LogFile.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/ResourcePool.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#include "Effects/FrameGeneration/FGBridgeProtocol.hpp"
#include "FrameGeneration.hpp"
#include "ShaderCompiler.hpp"
#include "Shaders/ShaderCompilerProtocol.hpp"

// Core's game registration entry point. The helper never starts the game hooks.
namespace Luma::Game {
void Init() {}
} // namespace Luma::Game

namespace {
using namespace Luma::Effects::SR;
using namespace Luma::Effects::SR::Bridge;
using Microsoft::WRL::ComPtr;
namespace Wrappers = Microsoft::WRL::Wrappers;
using Handle = Wrappers::HandleT<Wrappers::HandleTraits::HANDLETraits>;
namespace Interop = Luma::Display::D3D11::D3D12Interop;
namespace Allocator = Luma::Resources::Allocator::D3D11;
static_assert(TYPE_COUNT == PROVIDERS && INPUT_BINDINGS<ID3D11Resource>.size() == TEXTURES);

Handle Duplicate(HANDLE parent, uint64_t value)
{
   HANDLE result = nullptr;
   DuplicateHandle(parent, reinterpret_cast<HANDLE>(value), GetCurrentProcess(), &result, 0, FALSE, DUPLICATE_SAME_ACCESS);
   return Handle(result);
}

// Moves a new handle of this process to the game's
uint64_t Give(HANDLE parent, HANDLE handle)
{
   HANDLE result = nullptr;
   DuplicateHandle(GetCurrentProcess(), handle, parent, &result, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
   return uintptr_t(result);
}

// For Prepare. Its content doesn't matter, but for an exposure that isn't 0.
ComPtr<ID3D11Texture2D> CreateInput(ID3D11Device* device, ID3D11DeviceContext* context, const TextureInfo& info)
{
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11RenderTargetView> view;
   D3D11_TEXTURE2D_DESC desc = {info.width, info.height, 1, 1, DXGI_FORMAT(info.format), {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET, 0, 0};
   if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)))
   {
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE; // A format that isn't written
      device->CreateTexture2D(&desc, nullptr, &texture);
   }
   constexpr float GRAY[] = {0.5f, 0.5f, 0.5f, 0.5f};
   if (texture && SUCCEEDED(device->CreateRenderTargetView(texture.Get(), nullptr, &view)))
      context->ClearRenderTargetView(view.Get(), GRAY);
   return texture;
}

struct Renderer
{
   ComPtr<ID3D11Device5> device;
   ComPtr<ID3D11DeviceContext4> context;
   ComPtr<ID3D11Fence> fence, output_fence; // What it waits for and what it signals: one, unless they're the helper's
   Native::Backends backends;
   ComPtr<ID3D11Texture2D> textures[TEXTURES];
   uint32_t generation = 0;
   bool starts_over = false; // The histories have a Prepare's frames
   bool creates = false; // The textures and the fences are the helper's

   ~Renderer()
   {
      if (!device)
         return;
      context->ClearState();
      Providers::ForEach(backends, [](auto& provider) { Deinit(provider.state); });
      Interop::Release(device.Get());
      Allocator::ReleaseDeviceObjects(device.Get());
   }

   bool Start(HANDLE parent, Message& message)
   {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter1> adapter;
      const LUID luid = {message.luid_low, message.luid_high};
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))))
         return false;
      const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      ComPtr<ID3D11Device> base;
      ComPtr<ID3D11DeviceContext> immediate;
      if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, UINT(std::size(levels)), D3D11_SDK_VERSION, &base, nullptr, &immediate)) || FAILED(immediate.As(&context)) || FAILED(base.As(&device)))
         return false;
      creates = !message.fence;
      if (creates)
      {
         message.fence = CreateFence(parent, fence);
         message.output_fence = CreateFence(parent, output_fence);
         if (!message.fence || !message.output_fence)
            return false;
      }
      else
      {
         const Handle shared = Duplicate(parent, message.fence);
         if (!shared.IsValid() || FAILED(device->OpenSharedFence(shared.Get(), IID_PPV_ARGS(&fence))))
            return false;
         output_fence = fence;
      }

      Allocator::CreateDeviceObjects(device.Get());
      Providers::ForEach(backends, [&](auto& provider) {
         Providers::Init(provider, device.Get());
         const auto& cap = provider.state.capabilities;
         auto& info = message.providers[size_t(provider.type)];
         info = {cap.initialized, cap.supported, cap.auto_selectable, cap.min_resolution, cap.fsr4_supported_models};
         strncpy_s(info.version, cap.provider_version.c_str(), _TRUNCATE);
      });
      if (auto* interop = Interop::GetOrCreate(device.Get()))
         interop->depth_already_converted = true;
      return true;
   }

   // Its handle in the game's process, 0 without one
   uint64_t CreateFence(HANDLE parent, ComPtr<ID3D11Fence>& created) const
   {
      HANDLE shared = nullptr;
      const bool ok = SUCCEEDED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&created))) && SUCCEEDED(created->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared));
      return ok ? Give(parent, shared) : 0;
   }

   // The textures of the frames after this one.
   bool CreateTextures(HANDLE parent, Message& message)
   {
      ++message.generation; // The providers start over
      std::ranges::fill(message.textures, 0);
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         textures[i].Reset();
         const TextureInfo& info = message.create[i];
         if (!info.width)
            continue;
         const D3D11_TEXTURE2D_DESC desc = {info.width, info.height, 1, 1, DXGI_FORMAT(info.format), {1, 0}, D3D11_USAGE_DEFAULT,
            D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED};
         ComPtr<IDXGIResource1> resource;
         HANDLE shared = nullptr;
         HRESULT hr = device->CreateTexture2D(&desc, nullptr, &textures[i]);
         if (SUCCEEDED(hr))
            hr = textures[i].As(&resource);
         if (SUCCEEDED(hr))
            hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared);
         if (FAILED(hr))
         {
            Luma::Log::Warning("SR bridge: no texture {} for the game (hr=0x{:08X}, {}x{}, fmt={})", i, uint32_t(hr), info.width, info.height, info.format);
            return false;
         }
         message.textures[i] = Give(parent, shared);
         if (!message.textures[i])
            return false;
      }
      return true;
   }

   std::string last_error; // Logged

   // The game's side only knows that it failed
   void LogError(Type type, std::string_view reason)
   {
      std::string error = std::format("SR bridge: {} doesn't run, {}", GetTypeName(type), reason);
      if (error == last_error)
         return;
      Luma::Log::Error("{}", error);
      last_error = std::move(error);
   }

   // Or why it couldn't be done, with nothing signaled: the helper has to end then
   std::expected<void, std::string> DrawFrame(HANDLE parent, Message& message)
   {
      if (message.provider >= TYPE_COUNT || !message.generation)
         return std::unexpected("it has no provider or no textures");
      DrawInputs<ID3D11Resource> inputs;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (!creates && generation != message.generation)
         {
            textures[i].Reset();
            if (message.textures[i])
            {
               const Handle shared = Duplicate(parent, message.textures[i]);
               const HRESULT opened = shared.IsValid() ? device->OpenSharedResource1(shared.Get(), IID_PPV_ARGS(&textures[i])) : E_HANDLE;
               if (FAILED(opened))
                  return std::unexpected(std::format("the game's texture {} couldn't be opened (0x{:08X})", i, uint32_t(opened)));
            }
         }
         inputs.*INPUT_BINDINGS<ID3D11Resource>[i].field = textures[i].Get();
      }
      if (!HasRequiredInputs(inputs))
         return std::unexpected("an input is missing");
      if (const HRESULT waited = context->Wait(fence.Get(), message.input_value); FAILED(waited))
         return std::unexpected(std::format("it couldn't wait for the game (0x{:08X})", uint32_t(waited)));
      message.success = DrawWith(message, inputs, message.frame.reset != 0 || generation != message.generation || std::exchange(starts_over, false));
      generation = message.generation;
      Providers::ReleaseUnselected(backends, Type(message.provider), Luma::Resources::Pool::GetOptions().idle_evict_frames,
         [](auto& provider) { ReleaseResources(provider.state); });
      if (const HRESULT signaled = context->Signal(output_fence.Get(), message.input_value + 1); FAILED(signaled))
         return std::unexpected(std::format("it couldn't signal the game (0x{:08X})", uint32_t(signaled)));
      context->Flush();
      return {};
   }

   // Its answer waits for the GPU: a driver may compile on threads of its own, which only its commands wait for
   bool Prepare(Message& message)
   {
      if (message.provider >= TYPE_COUNT)
         return false;
      ComPtr<ID3D11Texture2D> own[TEXTURES];
      DrawInputs<ID3D11Resource> inputs;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (message.create[i].width)
            own[i] = CreateInput(device.Get(), context.Get(), message.create[i]);
         inputs.*INPUT_BINDINGS<ID3D11Resource>[i].field = own[i].Get();
      }
      starts_over = true;
      if (!HasRequiredInputs(inputs))
      {
         LogError(Type(message.provider), "its inputs couldn't be made");
         return false;
      }
      // With and without a history: they can take other shaders
      if (!DrawWith(message, inputs, true) || !DrawWith(message, inputs, false))
         return false;
      ComPtr<ID3D11Query> query;
      constexpr D3D11_QUERY_DESC EVENT = {D3D11_QUERY_EVENT, 0};
      HRESULT result = device->CreateQuery(&EVENT, &query);
      if (SUCCEEDED(result))
      {
         context->End(query.Get());
         while ((result = context->GetData(query.Get(), nullptr, 0, 0)) == S_FALSE)
            Sleep(1);
      }
      if (result != S_OK)
      {
         LogError(Type(message.provider), std::format("its first draws didn't end (0x{:08X})", uint32_t(result)));
      }
      return result == S_OK;
   }

   bool DrawWith(Message& message, const DrawInputs<ID3D11Resource>& inputs, bool reset)
   {
      const auto& s = message.settings;
      const SettingsData settings = {s.output_width, s.output_height, s.render_width, s.render_height, s.dynamic != 0,
         s.hdr != 0, s.inverted != 0, s.jittered != 0, s.auto_exposure != 0, s.preset,
         s.firefly != 0, ::FidelityFX::Fsr4Model(s.model)};
      const auto& f = message.frame;
      const DrawParams params = {f.width, f.height, f.jitter_x, f.jitter_y, {f.scale_x, f.scale_y}, f.fov, f.near_plane, f.far_plane, f.exposure,
         f.delta, message.frame_index, reset, f.sharpness, f.velocity, f.debug != 0};
      const bool drew = Providers::Visit(backends, Type(message.provider), [&](auto& provider) {
         auto& state = provider.state;
         state.refusal.reset();
         const bool ok = UpdateSettings(state, context.Get(), settings) && Evaluate(state, context.Get(), inputs, params);
         message.phases = uint32_t(GetJitterPhases(state));
         message.providers[message.provider].supported = state.capabilities.supported;
         if (!ok)
         {
            LogError(provider.type, state.refusal ? state.refusal->reason : "it isn't available, or didn't say why");
         }
         return ok;
      });
      context->ClearState();
      return drew;
   }
};

int Run(HANDLE parent, HANDLE request, HANDLE reply, Message& message)
{
   if (message.version != VERSION || message.command != Command::Initialize)
      return EXIT_OTHER_VERSION;
   Renderer renderer;
   if (!renderer.Start(parent, message))
      return 3;
   message.success = 1;
   const HANDLE wait[] = {parent, request};
   while (SetEvent(reply))
   {
      const DWORD result = WaitForMultipleObjects(2, wait, FALSE, INFINITE);
      if (result == WAIT_OBJECT_0 || message.command == Command::Shutdown)
         return 0;
      if (result != WAIT_OBJECT_0 + 1)
         return 4;
      std::expected<void, std::string> drawn;
      if (message.command == Command::Create && renderer.creates)
         message.success = renderer.CreateTextures(parent, message);
      else if (message.command == Command::Prepare)
         message.success = renderer.Prepare(message);
      else if (message.command == Command::Draw)
         drawn = renderer.DrawFrame(parent, message);
      else
         return 4;
      // The game starts another helper, whose devices work
      HRESULT device_state = renderer.device->GetDeviceRemovedReason();
      if (SUCCEEDED(device_state) && (!message.success || !drawn))
      {
         // FSR 4 and XeSS run on a D3D12 device
         Interop::Context* const interop = Interop::Find(renderer.device.Get());
         device_state = interop ? Interop::CheckDevice(*interop) : S_OK;
      }
      if (FAILED(device_state))
      {
         Luma::Log::Error("SR bridge: the device is lost (0x{:08X})", uint32_t(device_state));
         return EXIT_DEVICE_LOST;
      }
      if (!drawn)
      {
         Luma::Log::Error("SR bridge: a draw couldn't be done, {}", drawn.error());
         return EXIT_BAD_DRAW;
      }
   }
   return 5;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
   SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
   if (argc >= 3 && std::wstring_view(argv[1]) == Luma::Shaders::Compiler::Bridge::HELPER_ARGUMENT)
   {
      namespace Bridge = Luma::Shaders::Compiler::Bridge;
      if (argc != 6 || wcstoul(argv[2], nullptr, 10) != Bridge::VERSION)
         return int(Bridge::EXIT_OTHER_VERSION);
      const DWORD parent_id = wcstoul(argv[3], nullptr, 10);
      const Handle parent(OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, parent_id));
      const Handle ready = parent.IsValid() ? Duplicate(parent.Get(), wcstoull(argv[4], nullptr, 10)) : Handle();
      if (!ready.IsValid())
         return int(GetLastError());
      Luma::System::Paths::Initialize(); // Where DXC is. No log of its own: the replies have the errors, and another helper may write that file.
      return RunShaderCompiler(parent.Get(), parent_id, ready.Get(), argv[5]);
   }
   const bool generates_frames = argc == 4 && std::wstring_view(argv[1]) == Luma::Effects::FG::Bridge::HELPER_ARGUMENT;
   if (argc != 5 && !generates_frames)
      return 1;
   const Handle parent(OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, wcstoul(argv[generates_frames ? 2 : 1], nullptr, 10)));
   if (!parent.IsValid())
      return 1;
   if (generates_frames)
   {
      const Handle mapping = Duplicate(parent.Get(), wcstoull(argv[3], nullptr, 10));
      return mapping.IsValid() ? RunFrameGeneration(parent.Get(), mapping.Get()) : 1;
   }
   const Handle mapping = Duplicate(parent.Get(), wcstoull(argv[2], nullptr, 10));
   const Handle request = Duplicate(parent.Get(), wcstoull(argv[3], nullptr, 10));
   const Handle reply = Duplicate(parent.Get(), wcstoull(argv[4], nullptr, 10));
   if (!mapping.IsValid() || !request.IsValid() || !reply.IsValid())
      return 1;
   auto* message = static_cast<Message*>(MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Message)));
   if (!message)
      return 1;
   Luma::System::Paths::Initialize();
   Luma::Log::Open(Luma::System::Modules::GetSelfDirectory() / L"Luma-Upscaler.log");
   const int result = Run(parent.Get(), request.Get(), reply.Get(), *message);
   Luma::Log::Close();
   UnmapViewOfFile(message);
   return result;
}
