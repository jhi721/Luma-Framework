#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include "Effects/SuperResolution/D3D12/D3D12Providers.hpp"
#include "Effects/SuperResolution/SRBridgeProtocol.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Log/Log.hpp"
#include "Log/LogFile.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/ResourcePool.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#include "Effects/FrameGeneration/FGBridgeProtocol.hpp"
#include "FrameGeneration.hpp"
#include "Gpu.hpp"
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
namespace Lifetime = Luma::Hooks::Lifetime::D3D12;
namespace Allocator = Luma::Resources::Allocator::D3D12;
constexpr auto& BINDINGS = INPUT_BINDINGS<ID3D12Resource>;
static_assert(TYPE_COUNT == PROVIDERS && BINDINGS.size() == TEXTURES);

// A direct queue: FSR's exposure is cleared as a render target. With only 3 lists, recording waited for the GPU.
using Gpu = HelperGpu<D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, 8>;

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

HRESULT CreateTexture(ID3D12Device* device, const TextureInfo& info, D3D12_HEAP_FLAGS heap_flags, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& texture)
{
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = info.width, .Height = info.height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT(info.format), .SampleDesc = {.Count = 1}, .Flags = flags};
   return device->CreateCommittedResource(&HEAP, heap_flags, &desc, state, nullptr, IID_PPV_ARGS(texture.ReleaseAndGetAddressOf()));
}

// The state a provider has the texture in
D3D12_RESOURCE_STATES GetDrawState(size_t binding)
{
   return BINDINGS[binding].usage == InputUsage::Output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
}

bool HasNoTextures(const Message& message)
{
   return std::ranges::all_of(message.create, [](const TextureInfo& info) { return info.width == 0; });
}

struct Renderer
{
   Gpu gpu;
   ComPtr<ID3D12Fence> fence, output_fence; // What it waits for and what it signals: one, unless they're the helper's
   D3D12::Native::Backends<> backends;
   ComPtr<ID3D12Resource> textures[TEXTURES]; // In COMMON between the draws
   uint32_t generation = 0;
   bool starts_over = false; // The histories have a Prepare's frames
   bool creates = false; // The textures and the fences are the helper's

   ~Renderer()
   {
      if (!gpu.list) // It didn't start
         return;
      // A game that is gone may have left a draw waiting for its fence. What that uses can't be released.
      constexpr DWORD MAX_WAIT_MS = 3000;
      const Handle idle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      if (gpu.fence->GetCompletedValue() < gpu.value && (FAILED(gpu.fence->SetEventOnCompletion(gpu.value, idle.Get())) || WaitForSingleObject(idle.Get(), MAX_WAIT_MS) != WAIT_OBJECT_0))
      {
         Luma::Log::Warning("SR bridge: the GPU isn't done with the last draw, the process ends without releasing anything");
         Luma::Log::Close();
         TerminateProcess(GetCurrentProcess(), 0);
      }
      // The last references to the providers' objects go while their libraries are loaded
      Lifetime::ForgetReferences(gpu.list.Get());
      gpu.queue.Reset();
      Providers::ForEach(backends, [](auto& provider) { Deinit(provider.state); });
      Allocator::ReleaseDeviceObjects(gpu.device.Get());
   }

   bool Start(HANDLE parent, Message& message)
   {
      if (!gpu.Init({message.luid_low, message.luid_high}, D3D_FEATURE_LEVEL_11_0))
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
         if (!shared.IsValid() || FAILED(gpu.device->OpenSharedHandle(shared.Get(), IID_PPV_ARGS(&fence))))
            return false;
         output_fence = fence;
      }

      Allocator::CreateDeviceObjects(gpu.device.Get());
      Providers::ForEach(backends, [&](auto& provider) {
         if constexpr (requires { provider.state.frees_memory; })
            provider.state.frees_memory = true;
         Providers::Init(provider, gpu.device.Get());
         const auto& cap = provider.state.capabilities;
         auto& info = message.providers[size_t(provider.type)];
         info = {cap.initialized, cap.supported, cap.auto_selectable, cap.min_resolution, cap.fsr4_supported_models};
         strncpy_s(info.version, cap.provider_version.c_str(), _TRUNCATE);
      });
      return true;
   }

   // Its handle in the game's process, 0 without one
   uint64_t Share(HANDLE parent, ID3D12DeviceChild* object) const
   {
      HANDLE shared = nullptr;
      return SUCCEEDED(gpu.device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &shared)) ? Give(parent, shared) : 0;
   }

   uint64_t CreateFence(HANDLE parent, ComPtr<ID3D12Fence>& created) const
   {
      return SUCCEEDED(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&created))) ? Share(parent, created.Get()) : 0;
   }

   // For when no draw comes until another Prepare. Also releases what the last draws used.
   void ReleaseProviders()
   {
      if (Open() && Execute())
         gpu.Wait(gpu.value); // Also for the references' own signals, which come after the ones of the draws
      Providers::ForEach(backends, [](auto& provider) { ReleaseResources(provider.state); });
      Lifetime::MoveReferencesToQueue(gpu.queue.Get(), 0, nullptr); // Releases what the GPU is done with
      D3D12::Native::ReleaseRetired(backends);
   }

   // The textures of the frames after this one. None: see the protocol.
   bool CreateTextures(HANDLE parent, Message& message)
   {
      ++message.generation; // The providers start over
      std::ranges::fill(message.textures, 0);
      gpu.Wait(gpu.value); // The last draws use the old ones
      if (HasNoTextures(message))
         ReleaseProviders();
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         textures[i].Reset();
         const TextureInfo& info = message.create[i];
         if (!info.width)
            continue;
         const HRESULT hr = CreateTexture(gpu.device.Get(), info, D3D12_HEAP_FLAG_SHARED, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, textures[i]);
         if (SUCCEEDED(hr))
            message.textures[i] = Share(parent, textures[i].Get());
         if (!message.textures[i])
         {
            Luma::Log::Warning("SR bridge: no texture {} for the game (hr=0x{:08X}, {}x{}, fmt={})", i, uint32_t(hr), info.width, info.height, info.format);
            return false;
         }
      }
      return true;
   }

   // What the list used is kept until the GPU is done with it: no hook does it in this process
   bool Execute()
   {
      if (!gpu.Execute())
         return false;
      ID3D12CommandList* const lists[] = {gpu.list.Get()};
      Lifetime::MoveReferencesToQueue(gpu.queue.Get(), 1, lists);
      return true;
   }

   ID3D12GraphicsCommandList* Open()
   {
      Lifetime::ForgetReferences(gpu.list.Get());
      return gpu.Open();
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
      const bool has_new_textures = generation != message.generation;
      if (!creates && has_new_textures)
         gpu.Wait(gpu.value); // The last draws use the old ones
      DrawInputs<ID3D12Resource> inputs;
      std::vector<D3D12_RESOURCE_BARRIER> barriers;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (!creates && has_new_textures)
         {
            textures[i].Reset();
            if (message.textures[i])
            {
               const Handle shared = Duplicate(parent, message.textures[i]);
               const HRESULT opened = shared.IsValid() ? gpu.device->OpenSharedHandle(shared.Get(), IID_PPV_ARGS(&textures[i])) : E_HANDLE;
               if (FAILED(opened))
                  return std::unexpected(std::format("the game's texture {} couldn't be opened (0x{:08X})", i, uint32_t(opened)));
            }
         }
         inputs.*BINDINGS[i].field = textures[i].Get();
         if (textures[i])
            barriers.push_back({.Transition = {textures[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, GetDrawState(i)}});
      }
      if (!HasRequiredInputs(inputs))
         return std::unexpected("an input is missing");
      ID3D12GraphicsCommandList* const list = Open();
      if (!list)
         return std::unexpected("its command list couldn't be opened");
      list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      message.success = DrawWith(message, inputs, message.frame.reset != 0 || has_new_textures || std::exchange(starts_over, false));
      for (D3D12_RESOURCE_BARRIER& barrier : barriers)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      generation = message.generation;
      if (const HRESULT waited = gpu.queue->Wait(fence.Get(), message.input_value); FAILED(waited))
         return std::unexpected(std::format("it couldn't wait for the game (0x{:08X})", uint32_t(waited)));
      if (!Execute())
         return std::unexpected("its command list couldn't be executed");
      Providers::ReleaseUnselected(backends, Type(message.provider), Luma::Resources::Pool::GetOptions().idle_evict_frames,
         [](auto& provider) { ReleaseResources(provider.state); });
      D3D12::Native::ReleaseRetired(backends);
      if (const HRESULT signaled = gpu.queue->Signal(output_fence.Get(), message.input_value + 1); FAILED(signaled))
         return std::unexpected(std::format("it couldn't signal the game (0x{:08X})", uint32_t(signaled)));
      return {};
   }

   // Its answer waits for the GPU: a driver may compile on threads of its own, which only its commands wait for
   bool Prepare(Message& message)
   {
      if (message.provider >= TYPE_COUNT)
         return false;
      if (!creates)
      {
         // The game replaces the ones that don't fit anymore, and the next draw opens the new ones. Until then the memory is free for this Prepare.
         gpu.Wait(gpu.value);
         std::ranges::fill(textures, nullptr);
         generation = 0;
      }
      ID3D12GraphicsCommandList* const list = Open();
      if (!list)
         return false;
      ComPtr<ID3D12Resource> own[TEXTURES];
      DrawInputs<ID3D12Resource> inputs;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (message.create[i].width)
            own[i] = CreateInput(list, message.create[i], GetDrawState(i));
         inputs.*BINDINGS[i].field = own[i].Get();
      }
      starts_over = true;
      const bool has_inputs = HasRequiredInputs(inputs);
      if (!has_inputs)
         LogError(Type(message.provider), "its inputs couldn't be made");
      // With and without a history: they can take other shaders
      const bool drew = has_inputs && DrawWith(message, inputs, true) && DrawWith(message, inputs, false);
      if (!Execute())
      {
         LogError(Type(message.provider), "its first draws couldn't be executed");
         return false;
      }
      gpu.Wait(gpu.value); // Also for its textures
      D3D12::Native::ReleaseRetired(backends);
      return drew;
   }

   // For Prepare. Its content doesn't matter, but for an exposure that isn't 0.
   ComPtr<ID3D12Resource> CreateInput(ID3D12GraphicsCommandList* list, const TextureInfo& info, D3D12_RESOURCE_STATES state)
   {
      constexpr D3D12_RESOURCE_FLAGS WRITTEN = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      constexpr float GRAY[] = {0.5f, 0.5f, 0.5f, 0.5f};
      ComPtr<ID3D12Resource> texture;
      if (FAILED(CreateTexture(gpu.device.Get(), info, D3D12_HEAP_FLAG_NONE, WRITTEN, D3D12_RESOURCE_STATE_RENDER_TARGET, texture)))
      {
         CreateTexture(gpu.device.Get(), info, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_FLAG_NONE, state, texture); // A format that isn't written
         return texture;
      }
      constexpr D3D12_DESCRIPTOR_HEAP_DESC HEAP_DESC = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
      if (!view && FAILED(gpu.device->CreateDescriptorHeap(&HEAP_DESC, IID_PPV_ARGS(&view))))
         return nullptr;
      // The list has the view's content once the clear is recorded
      gpu.device->CreateRenderTargetView(texture.Get(), nullptr, view->GetCPUDescriptorHandleForHeapStart());
      list->ClearRenderTargetView(view->GetCPUDescriptorHandleForHeapStart(), GRAY, 0, nullptr);
      const D3D12_RESOURCE_BARRIER barrier = {.Transition = {texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, state}};
      list->ResourceBarrier(1, &barrier);
      return texture;
   }

   ComPtr<ID3D12DescriptorHeap> view; // CreateInput's

   bool DrawWith(Message& message, const DrawInputs<ID3D12Resource>& inputs, bool reset)
   {
      const auto& s = message.settings;
      const SettingsData settings = {s.output_width, s.output_height, s.render_width, s.render_height, s.dynamic != 0,
         s.hdr != 0, s.inverted != 0, s.jittered != 0, s.auto_exposure != 0, s.preset,
         s.firefly != 0, ::FidelityFX::Fsr4Model(s.model)};
      const auto& f = message.frame;
      const DrawParams params = {f.width, f.height, f.jitter_x, f.jitter_y, {f.scale_x, f.scale_y}, f.fov, f.near_plane, f.far_plane, f.exposure,
         f.delta, message.frame_index, reset, f.sharpness, f.velocity, f.debug != 0};
      return Providers::Visit(backends, Type(message.provider), [&](auto& provider) {
         auto& state = provider.state;
         state.refusal.reset();
         const bool ok = UpdateSettings(state, gpu.list.Get(), settings) && Evaluate(state, gpu.list.Get(), inputs, params);
         message.phases = uint32_t(GetJitterPhases(state));
         message.providers[message.provider].supported = state.capabilities.supported;
         if (!ok)
         {
            LogError(provider.type, state.refusal ? state.refusal->reason : "it isn't available, or didn't say why");
         }
         return ok;
      });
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
      if (message.command == Command::Create && (renderer.creates || HasNoTextures(message)))
         message.success = renderer.CreateTextures(parent, message);
      else if (message.command == Command::Prepare)
         message.success = renderer.Prepare(message);
      else if (message.command == Command::Draw)
         drawn = renderer.DrawFrame(parent, message);
      else
         return 4;
      // The game starts another helper, whose devices work
      const HRESULT device_state = renderer.gpu.device->GetDeviceRemovedReason();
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
