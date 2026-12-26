// A D3D11 app run on DXVK's d3d11.dll and dxgi.dll, so a Vulkan app whose shaders, descriptors and passes are DXVK's. Luma's dll is loaded into
// it under another name (DXVK's own dxgi.dll has the usual one) and Check.py reads its frames through the dev MCP.
// Usage: DxvkCaptureTest.exe <Luma's dll or -> [scaling]: then two draws to parts of the scene, the first between dispatches that tell the module
// to scale it. Runs until its stdin closes. DXVK_FILTER_DEVICE_NAME picks the gpu, DXVK_CONFIG its options.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "GpuLock.hpp"

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint32_t WIDTH = 640, HEIGHT = 360, COMPUTE_SIZE = 64;

// What Scene.hlsl does, as D3D11 takes it
constexpr std::string_view SHADERS = R"(
cbuffer Scene : register(b0) { float4 color; float4 scale; }
Texture2D<float4> source : register(t1);
SamplerState linear_sampler : register(s2);
RWTexture2D<float4> compute_output : register(u0);
// Never reached: the process id gives each run's shaders their own hashes, as the runs share a folder of replacements
// (a thread id of 524288 or more can't be, and the compiler would drop it)
static const uint NOWHERE = 1024 + PROCESS_ID % 500000;

float4 FullscreenVS(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position
{
   uv = float2((id << 1) & 2, id & 2);
   return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.25, 1.0);
}

float4 ScenePS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
   return uint(position.x) == NOWHERE ? 0.0 : color * scale.x * (uv.x < 0.5 ? 1.0 : 2.0);
}

float4 FinalPS(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
   return uint(position.x) == NOWHERE ? 0.0 : source.SampleLevel(linear_sampler, uv, 0) * scale.y;
}

[numthreads(8, 8, 1)]
void FillCS(uint3 id : SV_DispatchThreadID)
{
   compute_output[id.xy] = float4(id.x, id.y, id.x == NOWHERE ? 1.0 : 0.5, 1.0);
}
)";

void Check(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   printf("FAILED: %s (0x%08X)\n", what, uint32_t(result));
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 1); // Nothing more goes to a device that may be lost
}

ComPtr<ID3DBlob> Compile(const char* entry, const char* profile)
{
   ComPtr<ID3DBlob> code, errors;
   const std::string process = std::to_string(GetCurrentProcessId());
   const D3D_SHADER_MACRO defines[] = {{"PROCESS_ID", process.c_str()}, {}};
   const HRESULT result = D3DCompile(SHADERS.data(), SHADERS.size(), nullptr, defines, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (errors)
      printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
   Check(result, entry);
   return code;
}
} // namespace

int main(int argc, char** argv)
{
   RequireGpuLock();
   const bool scaling = argc == 3 && strcmp(argv[2], "scaling") == 0;
   Check(argc == 2 || scaling ? S_OK : E_INVALIDARG, "usage: <Luma's dll or -> [scaling]");
   // Before Vulkan is loaded, as a proxy dll of a game is
   if (strcmp(argv[1], "-") != 0)
      Check(LoadLibraryA(argv[1]) ? S_OK : HRESULT_FROM_WIN32(GetLastError()), "Luma's dll");

   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaDxvkCaptureTest"};
   RegisterClassW(&window_class);
   const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, window_class.lpszClassName, L"Luma DXVK capture test", WS_POPUP, 0, 0, WIDTH, HEIGHT, nullptr, nullptr,
      window_class.hInstance, nullptr);

   // DXVK's, from the app's folder
   const HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
   const auto create = d3d11 ? reinterpret_cast<decltype(&D3D11CreateDeviceAndSwapChain)>(GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain")) : nullptr;
   Check(create ? S_OK : E_FAIL, "d3d11.dll");
   const DXGI_SWAP_CHAIN_DESC swapchain_desc = {.BufferDesc = {.Width = WIDTH, .Height = HEIGHT, .Format = DXGI_FORMAT_B8G8R8A8_UNORM},
      .SampleDesc = {1, 0},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
      .BufferCount = 2,
      .OutputWindow = window,
      .Windowed = TRUE,
      .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD};
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<IDXGISwapChain> swapchain;
   Check(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &swapchain_desc, &swapchain, &device, nullptr, &context), "D3D11CreateDeviceAndSwapChain");

   const ComPtr<ID3DBlob> vertex_code = Compile("FullscreenVS", "vs_5_0"), scene_code = Compile("ScenePS", "ps_5_0"), final_code = Compile("FinalPS", "ps_5_0"),
                          fill_code = Compile("FillCS", "cs_5_0");
   ComPtr<ID3D11VertexShader> vertex_shader;
   ComPtr<ID3D11PixelShader> scene_shader, final_shader;
   ComPtr<ID3D11ComputeShader> fill_shader;
   Check(device->CreateVertexShader(vertex_code->GetBufferPointer(), vertex_code->GetBufferSize(), nullptr, &vertex_shader), "CreateVertexShader");
   Check(device->CreatePixelShader(scene_code->GetBufferPointer(), scene_code->GetBufferSize(), nullptr, &scene_shader), "CreatePixelShader");
   Check(device->CreatePixelShader(final_code->GetBufferPointer(), final_code->GetBufferSize(), nullptr, &final_shader), "CreatePixelShader");
   Check(device->CreateComputeShader(fill_code->GetBufferPointer(), fill_code->GetBufferSize(), nullptr, &fill_shader), "CreateComputeShader");

   const auto create_texture = [&](uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t bind) {
      const D3D11_TEXTURE2D_DESC desc = {width, height, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
      ComPtr<ID3D11Texture2D> texture;
      Check(device->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D");
      return texture;
   };
   const ComPtr<ID3D11Texture2D> scene = create_texture(WIDTH, HEIGHT, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
   const ComPtr<ID3D11Texture2D> depth = create_texture(WIDTH, HEIGHT, DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
   const ComPtr<ID3D11Texture2D> computed = create_texture(COMPUTE_SIZE, COMPUTE_SIZE, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   ComPtr<ID3D11RenderTargetView> scene_target;
   ComPtr<ID3D11ShaderResourceView> scene_view;
   ComPtr<ID3D11DepthStencilView> depth_view;
   ComPtr<ID3D11UnorderedAccessView> computed_view;
   Check(device->CreateRenderTargetView(scene.Get(), nullptr, &scene_target), "CreateRenderTargetView");
   Check(device->CreateShaderResourceView(scene.Get(), nullptr, &scene_view), "CreateShaderResourceView");
   Check(device->CreateDepthStencilView(depth.Get(), nullptr, &depth_view), "CreateDepthStencilView");
   Check(device->CreateUnorderedAccessView(computed.Get(), nullptr, &computed_view), "CreateUnorderedAccessView");
   const D3D11_BUFFER_DESC constants_desc = {32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
   ComPtr<ID3D11Buffer> constants;
   Check(device->CreateBuffer(&constants_desc, nullptr, &constants), "CreateBuffer");
   const D3D11_SAMPLER_DESC sampler_desc = {.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
      .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
      .ComparisonFunc = D3D11_COMPARISON_NEVER,
      .MaxLOD = D3D11_FLOAT32_MAX};
   ComPtr<ID3D11SamplerState> sampler;
   Check(device->CreateSamplerState(&sampler_desc, &sampler), "CreateSamplerState");

   std::atomic<bool> quit = false;
   std::thread([&quit] {
      while (getchar() != EOF)
         ;
      quit = true;
   }).detach();
   printf("ready\n");
   fflush(stdout);

   const D3D11_VIEWPORT viewport = {0.f, 0.f, float(WIDTH), float(HEIGHT), 0.f, 1.f}, half = {0.f, 0.f, WIDTH / 2.f, HEIGHT / 2.f, 0.f, 1.f},
                        quarter = {0.f, 0.f, WIDTH / 4.f, HEIGHT / 4.f, 0.f, 0.5f}; // In front of the draw before it
   while (!quit)
   {
      MSG message = {};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      Check(context->Map(constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "Map");
      const float values[8] = {1.f, 0.5f, 0.25f, 1.f, 0.5f, 0.5f, 0.f, 0.f};
      memcpy(mapped.pData, values, sizeof(values));
      context->Unmap(constants.Get(), 0);

      context->CSSetShader(fill_shader.Get(), nullptr, 0);
      context->CSSetUnorderedAccessViews(0, 1, computed_view.GetAddressOf(), nullptr);
      context->Dispatch(COMPUTE_SIZE / 8, COMPUTE_SIZE / 8, 1);

      context->RSSetViewports(1, scaling ? &half : &viewport);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShader(vertex_shader.Get(), nullptr, 0);
      context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
      const float black[4] = {};
      ID3D11ShaderResourceView* const no_view = nullptr;
      context->PSSetShaderResources(1, 1, &no_view);
      context->ClearRenderTargetView(scene_target.Get(), black);
      context->ClearDepthStencilView(depth_view.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
      context->OMSetRenderTargets(1, scene_target.GetAddressOf(), depth_view.Get());
      context->PSSetShader(scene_shader.Get(), nullptr, 0);
      context->Draw(3, 0);
      if (scaling)
      {
         context->Dispatch(1, 1, 1);
         context->RSSetViewports(1, &quarter);
         context->Draw(3, 0);
         context->RSSetViewports(1, &viewport);
      }

      ComPtr<ID3D11Texture2D> back_buffer;
      ComPtr<ID3D11RenderTargetView> back_buffer_view;
      Check(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)), "GetBuffer");
      Check(device->CreateRenderTargetView(back_buffer.Get(), nullptr, &back_buffer_view), "CreateRenderTargetView");
      context->OMSetRenderTargets(1, back_buffer_view.GetAddressOf(), nullptr);
      context->PSSetShaderResources(1, 1, scene_view.GetAddressOf());
      context->PSSetSamplers(2, 1, sampler.GetAddressOf());
      context->PSSetShader(final_shader.Get(), nullptr, 0);
      context->Draw(3, 0);
      Check(swapchain->Present(1, 0), "Present");
      Check(device->GetDeviceRemovedReason(), "a lost device");
   }
   printf("PASSED\n");
   fflush(stdout);
   ExitProcess(0);
}
