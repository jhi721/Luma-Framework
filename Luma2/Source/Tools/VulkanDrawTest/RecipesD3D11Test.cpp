// RecipesTest.cpp's counterpart on D3D11's software device: an app whose module supports both APIs still gets SM5's recipes for its DXBC.
// Usage: RecipesD3D11Test.exe <the module's vulkan-1.dll>. It prints the first frame's texel, and that of the next frame after each "t" in stdin, until that closes.

#include <atomic>
#include <cstdio>
#include <string_view>
#include <thread>

#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "../VulkanCaptureTest/GpuLock.hpp"

using Microsoft::WRL::ComPtr;

namespace {
constexpr std::string_view SHADERS = R"(
float4 FullscreenVS(uint id : SV_VertexID, out float3 color : COLOR) : SV_Position
{
   color = float3(1.5, 0.75, 3.0);
   return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.5, 1.0);
}

// A move with a saturation, all that SM5's recipe takes
float4 ClampedPS(float4 position : SV_Position, float3 color : COLOR) : SV_Target0 { return float4(saturate(color), 1.0); }
)";

void Check(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   printf("FAILED: %s (0x%08X)\n", what, uint32_t(result));
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 1);
}

ComPtr<ID3DBlob> Compile(const char* entry, const char* profile)
{
   ComPtr<ID3DBlob> code;
   Check(D3DCompile(SHADERS.data(), SHADERS.size(), nullptr, nullptr, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, nullptr), entry);
   return code;
}
} // namespace

int main(int argc, char** argv)
{
   RequireGpuLock();
   SetEnvironmentVariableA("LUMA_TEST_D3D11", "1"); // The module's option
   Check(argc == 2 && LoadLibraryA(argv[1]) ? S_OK : HRESULT_FROM_WIN32(GetLastError()), "the module's vulkan-1.dll");
   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaRecipesD3D11Test"};
   RegisterClassW(&window_class);
   const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, window_class.lpszClassName, L"Luma recipes D3D11 test", WS_POPUP, 0, 0, 160, 90, nullptr, nullptr, window_class.hInstance, nullptr);

   // Luma's hooks are on the system's dll once it loads
   const auto create = reinterpret_cast<decltype(&D3D11CreateDeviceAndSwapChain)>(GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11CreateDeviceAndSwapChain"));
   const DXGI_SWAP_CHAIN_DESC swapchain_desc = {.BufferDesc = {.Width = 160, .Height = 90, .Format = DXGI_FORMAT_R8G8B8A8_UNORM},
      .SampleDesc = {1, 0},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
      .BufferCount = 2,
      .OutputWindow = window,
      .Windowed = TRUE,
      .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD};
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<IDXGISwapChain> swapchain;
   Check(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &swapchain_desc, &swapchain, &device, nullptr, &context), "D3D11CreateDeviceAndSwapChain");

   const ComPtr<ID3DBlob> vertex_code = Compile("FullscreenVS", "vs_5_0"), pixel_code = Compile("ClampedPS", "ps_5_0");
   ComPtr<ID3D11VertexShader> vertex_shader;
   ComPtr<ID3D11PixelShader> pixel_shader;
   Check(device->CreateVertexShader(vertex_code->GetBufferPointer(), vertex_code->GetBufferSize(), nullptr, &vertex_shader), "CreateVertexShader");
   Check(device->CreatePixelShader(pixel_code->GetBufferPointer(), pixel_code->GetBufferSize(), nullptr, &pixel_shader), "CreatePixelShader");
   D3D11_TEXTURE2D_DESC desc = {.Width = 4, .Height = 4, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R32G32B32A32_FLOAT, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_RENDER_TARGET};
   ComPtr<ID3D11Texture2D> target, copy;
   Check(device->CreateTexture2D(&desc, nullptr, &target), "CreateTexture2D");
   ComPtr<ID3D11RenderTargetView> view;
   Check(device->CreateRenderTargetView(target.Get(), nullptr, &view), "CreateRenderTargetView");
   desc.Usage = D3D11_USAGE_STAGING;
   desc.BindFlags = 0;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   Check(device->CreateTexture2D(&desc, nullptr, &copy), "CreateTexture2D");

   std::atomic<int> asked = 1; // Texels to print: the first frame's
   std::atomic<bool> quit = false;
   std::thread([&] {
      for (int read = 0; (read = getchar()) != EOF;)
         asked += read == 't';
      quit = true;
   }).detach();
   constexpr D3D11_VIEWPORT VIEWPORT = {.Width = 4.f, .Height = 4.f, .MaxDepth = 1.f};
   while (!quit)
   {
      MSG message = {};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      const bool tells = asked > 0;
      context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
      context->RSSetViewports(1, &VIEWPORT);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->VSSetShader(vertex_shader.Get(), nullptr, 0);
      context->PSSetShader(pixel_shader.Get(), nullptr, 0);
      context->Draw(3, 0);
      context->CopyResource(copy.Get(), target.Get());
      if (tells)
      {
         D3D11_MAPPED_SUBRESOURCE mapped = {};
         Check(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
         const float* texel = static_cast<const float*>(mapped.pData);
         printf("texels ClampedPS=%g,%g,%g,%g\n", texel[0], texel[1], texel[2], texel[3]);
         fflush(stdout);
         context->Unmap(copy.Get(), 0);
         asked--;
      }
      Check(swapchain->Present(1, 0), "Present");
   }
   printf("0 failures\n");
   fflush(stdout);
   ExitProcess(0);
}
