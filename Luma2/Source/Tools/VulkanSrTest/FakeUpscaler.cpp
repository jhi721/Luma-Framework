// A Luma-Upscaler.exe that misbehaves, for the runs of the 32 bit app about the 64 bit helper: what it does is in LUMA_TEST_HELPER (see Run.py).
// Its DLSS fills the output with HELPER_COLOR, by a copy: a driver may skip a clear to the color it cleared to before, as it can't see that Vulkan
// wrote the texture since. The app puts it in the real one's place, once that has compiled the shaders.

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <Windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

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

struct Gpu
{
   ComPtr<ID3D11Device5> device;
   ComPtr<ID3D11DeviceContext4> context;

   bool Create(const Message& message)
   {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter1> adapter;
      ComPtr<ID3D11Device> base;
      ComPtr<ID3D11DeviceContext> immediate;
      constexpr D3D_FEATURE_LEVEL LEVEL = D3D_FEATURE_LEVEL_11_1;
      return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid({message.luid_low, message.luid_high}, IID_PPV_ARGS(&adapter))) &&
         SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &LEVEL, 1, D3D11_SDK_VERSION, &base, nullptr, &immediate)) && SUCCEEDED(base.As(&device)) && SUCCEEDED(immediate.As(&context));
   }
};

struct Fences
{
   ComPtr<ID3D11Fence> input, output;
   HANDLE input_handle = nullptr, output_handle = nullptr;

   bool Create(ID3D11Device5* device)
   {
      return SUCCEEDED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&input))) && SUCCEEDED(input->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &input_handle)) &&
         SUCCEEDED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&output))) && SUCCEEDED(output->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &output_handle));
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
   if (!message || !gpu.Create(*message) || !fences.Create(gpu.device.Get()))
      return 1;
   message->fence = Give(helper, fences.input_handle);
   message->output_fence = Give(helper, fences.output_handle);
   SetEvent(made);
   Sleep(INFINITE);
   return 0;
}

bool OpenHeldFences(const wchar_t* path, HANDLE mapping, const Message& message, ID3D11Device5* device, Fences& fences)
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
   return SUCCEEDED(device->OpenSharedFence(fences.input_handle, IID_PPV_ARGS(&fences.input))) && SUCCEEDED(device->OpenSharedFence(fences.output_handle, IID_PPV_ARGS(&fences.output)));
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
   if (!gpu.Create(*message))
      return 3;
   const auto& [device, context] = gpu;
   Fences fences;
   wchar_t path[MAX_PATH] = {};
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   if (mode == "hangfences" ? !OpenHeldFences(path, mapping, *message, device.Get(), fences) : !fences.Create(device.Get()))
      return 4;
   message->fence = Give(parent, fences.input_handle);
   message->output_fence = Give(parent, fences.output_handle);
   for (size_t i = 0; i < PROVIDERS; i++)
      message->providers[i] = {.initialized = 1, .supported = i == DLSS, .automatic = i == DLSS, .minimum = 32};
   message->success = 1;
   message->phases = 32;

   std::array<ComPtr<ID3D11Texture2D>, TEXTURES> textures;
   ComPtr<ID3D11Texture2D> filled; // Of the output's size
   const HANDLE wait[] = {parent, request};
   const bool is_asked = mode == "destroy" || mode == "noreply";
   for (int draws = 0; SetEvent(reply);)
   {
      if (WaitForMultipleObjects(2, wait, FALSE, INFINITE) != WAIT_OBJECT_0 + 1 || message->command == Command::Shutdown)
         return 0;
      if (message->command == Command::Create)
      {
         for (size_t i = 0; i < TEXTURES; i++)
         {
            textures[i].Reset();
            message->textures[i] = 0;
            const TextureInfo& info = message->create[i];
            if (!info.width)
               continue;
            const D3D11_TEXTURE2D_DESC desc = {info.width, info.height, 1, 1, DXGI_FORMAT(info.format), {1, 0}, D3D11_USAGE_DEFAULT,
               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED};
            ComPtr<IDXGIResource1> resource;
            HANDLE shared = nullptr;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &textures[i])) || FAILED(textures[i].As(&resource)) ||
               FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared)))
               return 5;
            message->textures[i] = Give(parent, shared);
         }
         filled.Reset();
         if (textures[OUTPUT])
         {
            D3D11_TEXTURE2D_DESC desc = {};
            textures[OUTPUT]->GetDesc(&desc);
            desc.MiscFlags = 0;
            ComPtr<ID3D11RenderTargetView> view;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &filled)) || FAILED(device->CreateRenderTargetView(filled.Get(), nullptr, &view)))
               return 5;
            context->ClearRenderTargetView(view.Get(), HELPER_COLOR);
         }
         message->success = 1;
         continue;
      }
      if (message->command == Command::Prepare)
      {
         if (mode == "prepare")
            Sleep(HELPER_PREPARE_TIME);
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
      context->Wait(fences.input.Get(), message->input_value);
      message->success = mode != "refuse";
      if (message->success)
      {
         if (!filled)
            return 6;
         context->CopyResource(textures[OUTPUT].Get(), filled.Get());
      }
      context->Signal(fences.output.Get(), message->input_value + 1);
      context->Flush();
      if (fails)
         Sleep(INFINITE);
   }
   return 7;
}
