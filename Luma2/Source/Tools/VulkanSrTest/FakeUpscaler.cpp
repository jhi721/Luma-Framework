// A Luma-Upscaler.exe that misbehaves, for the runs of the 32 bit app about the 64 bit helper: what it does is in LUMA_TEST_HELPER (see Run.py).
// Its DLSS fills the output with HELPER_COLOR, by a copy: a driver may skip a clear to the color it cleared to before, as it can't see that Vulkan
// wrote the texture since. The app puts it in the real one's place, once that has compiled the shaders.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../SRBridgeHelper/Gpu.hpp"
#include "Effects/SuperResolution/SRBridgeProtocol.hpp"
#include "Steps.hpp"

namespace {
using namespace Luma::Effects::SR::Bridge;
using Microsoft::WRL::ComPtr;
constexpr int GOOD_DRAWS = 12; // Before it fails
constexpr size_t DLSS = 0, OUTPUT = 3; // SR::Type::Dlss, and Sr::OUTPUT of the bindings

HANDLE Move(HANDLE handle, HANDLE from, HANDLE to, DWORD options)
{
   HANDLE result = nullptr;
   DuplicateHandle(from, handle, to, &result, 0, FALSE, DUPLICATE_SAME_ACCESS | options);
   return result;
}

uint64_t Give(HANDLE parent, HANDLE handle)
{
   return uintptr_t(Move(handle, GetCurrentProcess(), parent, DUPLICATE_CLOSE_SOURCE));
}

// Once for the app, which removes the file: the next helper works
bool FailsNow()
{
   if (std::filesystem::exists(HELPER_FAILED))
      return false;
   std::ofstream(HELPER_FAILED) << "failed";
   return true;
}

using Gpu = HelperGpu<D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, 8>;

bool Create(Gpu& gpu, const Message& message)
{
   return gpu.Init({message.luid_low, message.luid_high}, D3D_FEATURE_LEVEL_11_0);
}

bool CreateTexture(ID3D12Device* device, const TextureInfo& info, D3D12_HEAP_FLAGS heap_flags, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& texture)
{
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = info.width, .Height = info.height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT(info.format), .SampleDesc = {.Count = 1}, .Flags = flags};
   return SUCCEEDED(device->CreateCommittedResource(&HEAP, heap_flags, &desc, state, nullptr, IID_PPV_ARGS(texture.ReleaseAndGetAddressOf())));
}

void ChangeState(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   const D3D12_RESOURCE_BARRIER barrier = {.Transition = {texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
   list->ResourceBarrier(1, &barrier);
}

// What the draws copy, with HELPER_COLOR in it
struct Filled
{
   ComPtr<ID3D12DescriptorHeap> view;
   ComPtr<ID3D12Resource> texture; // Of the output's size, in COPY_SOURCE

   bool Create(Gpu& gpu, const TextureInfo& info)
   {
      constexpr D3D12_DESCRIPTOR_HEAP_DESC HEAP_DESC = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
      if ((!view && FAILED(gpu.device->CreateDescriptorHeap(&HEAP_DESC, IID_PPV_ARGS(&view)))) ||
         !CreateTexture(gpu.device.Get(), info, D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, texture))
         return false;
      ID3D12GraphicsCommandList* const list = gpu.Open();
      if (!list)
         return false;
      const D3D12_CPU_DESCRIPTOR_HANDLE target = view->GetCPUDescriptorHandleForHeapStart();
      gpu.device->CreateRenderTargetView(texture.Get(), nullptr, target);
      list->ClearRenderTargetView(target, HELPER_COLOR, 0, nullptr);
      ChangeState(list, texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      return gpu.Execute();
   }
};

struct Fences
{
   ComPtr<ID3D12Fence> input, output;
   HANDLE input_handle = nullptr, output_handle = nullptr;

   bool Create(ID3D12Device* device)
   {
      return SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&input))) && SUCCEEDED(device->CreateSharedHandle(input.Get(), nullptr, GENERIC_ALL, nullptr, &input_handle)) &&
         SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&output))) && SUCCEEDED(device->CreateSharedHandle(output.Get(), nullptr, GENERIC_ALL, nullptr, &output_handle));
   }
};

// "hangfences": another process makes the fences, and ends with the app's job only. The driver ends no wait for them when the helper dies, as if that
// took it forever.
int Hold(wchar_t** argv)
{
   const HANDLE helper = OpenProcess(PROCESS_DUP_HANDLE, FALSE, wcstoul(argv[2], nullptr, 10));
   const HANDLE mapping = Move(reinterpret_cast<HANDLE>(wcstoull(argv[3], nullptr, 10)), helper, GetCurrentProcess(), 0);
   const HANDLE made = Move(reinterpret_cast<HANDLE>(wcstoull(argv[4], nullptr, 10)), helper, GetCurrentProcess(), 0);
   auto* const message = static_cast<Message*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Message)));
   Gpu gpu;
   Fences fences;
   if (!message || !Create(gpu, *message) || !fences.Create(gpu.device.Get()))
      return 1;
   message->fence = Give(helper, fences.input_handle);
   message->output_fence = Give(helper, fences.output_handle);
   SetEvent(made);
   Sleep(INFINITE);
   return 0;
}

bool OpenHeldFences(const wchar_t* path, HANDLE mapping, const Message& message, ID3D12Device* device, Fences& fences)
{
   const HANDLE made = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   std::wstring arguments = L"\"" + std::wstring(path) + L"\" hold " + std::to_wstring(GetCurrentProcessId()) + L" " + std::to_wstring(uintptr_t(mapping)) + L" " + std::to_wstring(uintptr_t(made));
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION info = {};
   if (!CreateProcessW(path, arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info))
      return false;
   const HANDLE handles[] = {made, info.hProcess};
   if (WaitForMultipleObjects(2, handles, FALSE, 10000) != WAIT_OBJECT_0)
      return false;
   fences.input_handle = reinterpret_cast<HANDLE>(uintptr_t(message.fence));
   fences.output_handle = reinterpret_cast<HANDLE>(uintptr_t(message.output_fence));
   return SUCCEEDED(device->OpenSharedHandle(fences.input_handle, IID_PPV_ARGS(&fences.input))) && SUCCEEDED(device->OpenSharedHandle(fences.output_handle, IID_PPV_ARGS(&fences.output)));
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
   wchar_t folder[MAX_PATH] = {};
   GetModuleFileNameW(nullptr, folder, MAX_PATH);
   std::filesystem::current_path(std::filesystem::path(folder).parent_path());
   char name[32] = {};
   GetEnvironmentVariableA("LUMA_TEST_HELPER", name, DWORD(std::size(name)));
   const std::string_view mode = name;
   if (mode == "version")
      return EXIT_OTHER_VERSION;
   if (argc != 5)
      return 1;
   if (std::wstring_view(argv[1]) == L"hold")
      return Hold(argv);

   const HANDLE parent = OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, wcstoul(argv[1], nullptr, 10));
   std::array<HANDLE, 3> handles = {};
   for (size_t i = 0; i < handles.size(); i++)
      handles[i] = Move(reinterpret_cast<HANDLE>(wcstoull(argv[i + 2], nullptr, 10)), parent, GetCurrentProcess(), 0);
   const auto [mapping, request, reply] = handles;
   auto* const message = static_cast<Message*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Message)));
   if (!message || message->version != VERSION)
      return 1;
   if (mode == "late")
      Sleep(HELPER_START_DELAY);

   Gpu gpu;
   if (!Create(gpu, *message))
      return 3;
   Fences fences;
   wchar_t path[MAX_PATH] = {};
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   if (mode == "hangfences" ? !OpenHeldFences(path, mapping, *message, gpu.device.Get(), fences) : !fences.Create(gpu.device.Get()))
      return 4;
   message->fence = Give(parent, fences.input_handle);
   message->output_fence = Give(parent, fences.output_handle);
   for (size_t i = 0; i < PROVIDERS; i++)
      message->providers[i] = {.initialized = 1, .supported = i == DLSS, .automatic = i == DLSS, .minimum = 32};
   message->success = 1;
   message->phases = 32;

   std::array<ComPtr<ID3D12Resource>, TEXTURES> textures; // In COMMON between the draws
   Filled filled;
   const HANDLE wait[] = {parent, request};
   const bool is_asked = mode == "destroy" || mode == "noreply";
   for (int draws = 0; SetEvent(reply);)
   {
      if (WaitForMultipleObjects(2, wait, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
         TerminateProcess(GetCurrentProcess(), 0); // The app may have left a draw waiting for its fence. What that uses can't be released.
      if (message->command == Command::Shutdown)
      {
         gpu.Wait(gpu.value);
         return 0;
      }
      if (message->command == Command::Create)
      {
         gpu.Wait(gpu.value); // The last draws use the old ones
         for (size_t i = 0; i < TEXTURES; i++)
         {
            textures[i].Reset();
            message->textures[i] = 0;
            const TextureInfo& info = message->create[i];
            if (!info.width)
               continue;
            HANDLE shared = nullptr;
            if (!CreateTexture(gpu.device.Get(), info, D3D12_HEAP_FLAG_SHARED, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, textures[i]) ||
               FAILED(gpu.device->CreateSharedHandle(textures[i].Get(), nullptr, GENERIC_ALL, nullptr, &shared)))
               return 5;
            message->textures[i] = Give(parent, shared);
         }
         filled.texture.Reset();
         if (std::ranges::none_of(message->create, &TextureInfo::width))
            std::ofstream(HELPER_RELEASED, std::ios::app) << "R";
         if (textures[OUTPUT] && !filled.Create(gpu, message->create[OUTPUT]))
            return 5;
         message->success = 1;
         continue;
      }
      if (message->command == Command::Prepare)
      {
         if (mode == "prepare")
            Sleep(HELPER_PREPARE_TIME);
         if (mode == "abandoned" && FailsNow())
            Sleep(HELPER_ABANDONED_TIME);
         if (mode == "prepareends")
            return 8;
         message->success = mode != "preparerefused";
         continue;
      }
      if (draws++ == GOOD_DRAWS)
      {
         // The queue waits for the output's fence meanwhile
         if (mode == "slow" && FailsNow())
            Sleep(HELPER_SLOW_REPLY);
         if (mode == "die" && FailsNow())
         {
            Sleep(200);
            TerminateProcess(GetCurrentProcess(), 9);
         }
         if (mode.starts_with("hang") && FailsNow())
            Sleep(INFINITE);
      }
      const bool fails = is_asked && std::filesystem::exists(HELPER_ASKED) && FailsNow();
      if (fails && mode == "destroy")
         Sleep(INFINITE);
      gpu.queue->Wait(fences.input.Get(), message->input_value);
      message->success = mode != "refuse";
      if (message->success)
      {
         ID3D12GraphicsCommandList* const list = filled.texture ? gpu.Open() : nullptr;
         if (!list)
            return 6;
         ID3D12Resource* const output = textures[OUTPUT].Get();
         ChangeState(list, output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
         list->CopyResource(output, filled.texture.Get());
         ChangeState(list, output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
         if (!gpu.Execute())
            return 6;
      }
      gpu.queue->Signal(fences.output.Get(), message->input_value + 1);
      if (fails)
         Sleep(INFINITE);
   }
   return 7;
}
