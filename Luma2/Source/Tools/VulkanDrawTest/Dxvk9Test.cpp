// A 32 bit D3D9 game on DXVK's d3d9.dll: a scene drawn to a float target, which the last draw samples. Luma's dll is loaded before, as DXVK would load
// it from the game's folder. Check.py reads the frames through the dev MCP. The bytecode goes to "ScenePS.dxso" and "FinalPS.dxso".
// Usage: Dxvk9Test.exe <Luma's dll> [hdr]. Runs until its stdin closes. A "t" in stdin tells the back buffer's first texel.
// With "hdr": a scene above 1 goes through two 8 bit targets, by a draw and a StretchRect, to the back buffer. A "b" in stdin makes the window borderless
// at the desktop's size, an "f" exclusive fullscreen in the desktop's mode, a "w" the window it was: the client area after each is printed. With VK_LAYER_LUMA_present, its surface has HDR.

#include <atomic>
#include <cstdio>
#include <fstream>
#include <string_view>
#include <string>
#include <thread>

#include <Windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include "../VulkanCaptureTest/GpuLock.hpp"
#include "PresentLayer.hpp"

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT WIDTH = 640, HEIGHT = 360, HDR_WIDTH = 480; // Not the display's aspect ratio

constexpr std::string_view SHADERS = R"(
float4 color : register(c5); // Not at the start of where DXVK 3 has it
sampler2D source : register(s0);

float4 FullscreenVS(float4 position : POSITION, inout float2 uv : TEXCOORD0) : POSITION { return position; }
float4 ScenePS(float2 uv : TEXCOORD0) : COLOR { return color * (uv.x < 0.5 ? 1.0 : 2.0); }
float4 FinalPS(float2 uv : TEXCOORD0) : COLOR { return tex2D(source, uv) * 0.5; }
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
   const HRESULT result = D3DCompile(SHADERS.data(), SHADERS.size(), nullptr, nullptr, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (errors)
      printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
   Check(result, entry);
   std::ofstream(std::string(entry) + ".dxso", std::ios::binary).write(static_cast<const char*>(code->GetBufferPointer()), std::streamsize(code->GetBufferSize()));
   return code;
}
} // namespace

int main(int argc, char** argv)
{
   RequireGpuLock();
   const bool hdr = argc == 3 && std::string_view(argv[2]) == "hdr";
   Check((argc == 2 || hdr) && LoadLibraryA(argv[1]) ? S_OK : HRESULT_FROM_WIN32(GetLastError()), "Luma's dll");
   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaDxvk9Test"};
   RegisterClassW(&window_class);
   const UINT width = hdr ? HDR_WIDTH : WIDTH;
   const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, window_class.lpszClassName, L"Luma DXVK D3D9 test", WS_POPUP, 0, 0, int(width), HEIGHT, nullptr, nullptr,
      window_class.hInstance, nullptr);

   // DXVK's, from the app's folder
   const HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
   const auto create = d3d9 ? reinterpret_cast<decltype(&Direct3DCreate9)>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr;
   ComPtr<IDirect3D9> direct3d;
   if (create)
      direct3d.Attach(create(D3D_SDK_VERSION));
   Check(direct3d ? S_OK : E_FAIL, "Direct3DCreate9");
   if (const HMODULE layer = GetModuleHandleW(L"PresentLayer.dll")) // Loaded with DXVK's instance
      reinterpret_cast<PresentLayerSetFormats>(GetProcAddress(layer, "SetFormats"))(SurfaceFormats::Hdr);
   D3DPRESENT_PARAMETERS parameters = {.BackBufferWidth = width,
      .BackBufferHeight = HEIGHT,
      .BackBufferFormat = D3DFMT_X8R8G8B8,
      .BackBufferCount = 1,
      .SwapEffect = D3DSWAPEFFECT_DISCARD,
      .hDeviceWindow = window,
      .Windowed = TRUE,
      .PresentationInterval = D3DPRESENT_INTERVAL_ONE};
   ComPtr<IDirect3DDevice9> device;
   Check(direct3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &parameters, &device), "CreateDevice");

   const ComPtr<ID3DBlob> vertex_code = Compile("FullscreenVS", "vs_3_0"), scene_code = Compile("ScenePS", "ps_3_0"), final_code = Compile("FinalPS", "ps_3_0");
   ComPtr<IDirect3DVertexShader9> vertex_shader;
   ComPtr<IDirect3DPixelShader9> scene_shader, final_shader;
   Check(device->CreateVertexShader(static_cast<const DWORD*>(vertex_code->GetBufferPointer()), &vertex_shader), "CreateVertexShader");
   Check(device->CreatePixelShader(static_cast<const DWORD*>(scene_code->GetBufferPointer()), &scene_shader), "CreatePixelShader");
   Check(device->CreatePixelShader(static_cast<const DWORD*>(final_code->GetBufferPointer()), &final_shader), "CreatePixelShader");

   struct Target
   {
      ComPtr<IDirect3DTexture9> texture;
      ComPtr<IDirect3DSurface9> surface;
   };

   Target scene, graded, copied; // The last two with "hdr"
   ComPtr<IDirect3DSurface9> back_buffer;
   const auto create_targets = [&] {
      const auto create_target = [&](Target& target, D3DFORMAT format) {
         Check(device->CreateTexture(parameters.BackBufferWidth, parameters.BackBufferHeight, 1, D3DUSAGE_RENDERTARGET, format, D3DPOOL_DEFAULT, &target.texture, nullptr), "CreateTexture");
         Check(target.texture->GetSurfaceLevel(0, &target.surface), "GetSurfaceLevel");
      };
      create_target(scene, D3DFMT_A16B16G16R16F);
      if (hdr)
      {
         create_target(graded, D3DFMT_A8R8G8B8);
         create_target(copied, D3DFMT_A8R8G8B8);
      }
      Check(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buffer), "GetBackBuffer");
   };
   create_targets();

   std::atomic<int> command = 0;
   std::thread([&command] {
      int read = 0;
      while ((read = getchar()) != EOF)
         command = read;
      command = EOF;
   }).detach();
   const auto set_window = [&](int mode) {
      D3DDISPLAYMODE desktop = {};
      Check(direct3d->GetAdapterDisplayMode(D3DADAPTER_DEFAULT, &desktop), "GetAdapterDisplayMode");
      parameters.Windowed = mode != 'f';
      parameters.BackBufferWidth = mode == 'w' ? width : desktop.Width;
      parameters.BackBufferHeight = mode == 'w' ? HEIGHT : desktop.Height;
      parameters.FullScreen_RefreshRateInHz = mode == 'f' ? desktop.RefreshRate : 0; // The mode it has: the display doesn't change
      if (mode != 'f')
         SetWindowPos(window, nullptr, 0, 0, int(parameters.BackBufferWidth), int(parameters.BackBufferHeight), SWP_NOZORDER | SWP_NOACTIVATE);
      device->SetRenderTarget(0, back_buffer.Get());
      device->SetTexture(0, nullptr);
      scene = graded = copied = {};
      back_buffer.Reset();
      Check(device->Reset(&parameters), "Reset");
      create_targets();
      RECT client = {};
      GetClientRect(window, &client);
      printf("client %ldx%ld of %ux%u\nwindow %c\n", client.right, client.bottom, parameters.BackBufferWidth, parameters.BackBufferHeight, mode); // The first is DXVK's doing
      fflush(stdout);
   };
   const auto tell_texel = [&] {
      ComPtr<IDirect3DSurface9> read;
      Check(device->CreateOffscreenPlainSurface(parameters.BackBufferWidth, parameters.BackBufferHeight, parameters.BackBufferFormat, D3DPOOL_SYSTEMMEM, &read, nullptr), "CreateOffscreenPlainSurface");
      Check(device->GetRenderTargetData(back_buffer.Get(), read.Get()), "GetRenderTargetData");
      D3DLOCKED_RECT locked = {};
      Check(read->LockRect(&locked, nullptr, D3DLOCK_READONLY), "LockRect");
      printf("texel %06X\n", *static_cast<const uint32_t*>(locked.pBits) & 0xFFFFFF);
      fflush(stdout);
      read->UnlockRect();
   };
   printf("ready\n");
   fflush(stdout);

   // Halved by each draw after it
   const float color = hdr ? 4.f : 1.f;
   const float scene_color[] = {color, color / 2.f, color / 4.f, 1.f};
   constexpr float TRIANGLE[][6] = {{-1.f, 1.f, 0.5f, 1.f, 0.f, 0.f}, {3.f, 1.f, 0.5f, 1.f, 2.f, 0.f}, {-1.f, -3.f, 0.5f, 1.f, 0.f, 2.f}};
   const auto draw = [&](const Target& source, IDirect3DSurface9* target) {
      device->SetRenderTarget(0, target);
      device->SetTexture(0, source.texture.Get());
      Check(device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, TRIANGLE, sizeof(TRIANGLE[0])), "DrawPrimitiveUP");
   };
   while (command != EOF)
   {
      const int mode = command.exchange(0);
      if (mode == EOF)
         break;
      if (mode == 'b' || mode == 'f' || mode == 'w')
         set_window(mode);
      MSG message = {};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      Check(device->BeginScene(), "BeginScene");
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetFVF(D3DFVF_XYZW | D3DFVF_TEX1);
      device->SetVertexShader(vertex_shader.Get());
      device->SetPixelShader(scene_shader.Get());
      device->SetPixelShaderConstantF(5, scene_color, 1);
      draw({}, scene.surface.Get());
      device->SetPixelShader(final_shader.Get());
      if (hdr)
      {
         draw(scene, graded.surface.Get());
         Check(device->StretchRect(graded.surface.Get(), nullptr, copied.surface.Get(), nullptr, D3DTEXF_NONE), "StretchRect");
      }
      draw(hdr ? copied : scene, back_buffer.Get());
      Check(device->EndScene(), "EndScene");
      if (mode == 't')
         tell_texel();
      Check(device->Present(nullptr, nullptr, nullptr, nullptr), "Present");
      if (hdr)
      {
         // DXVK presents on another thread. Without waiting for it, the next frame's first draws can be recorded before a capture that starts at the present.
         ComPtr<IDirect3DQuery9> presented;
         Check(device->CreateQuery(D3DQUERYTYPE_EVENT, &presented), "CreateQuery");
         Check(presented->Issue(D3DISSUE_END), "Issue");
         while (presented->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE)
            SwitchToThread();
      }
   }
   printf("PASSED\n");
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 0); // DXVK 2 and 3 make 0x87A of ExitProcess(0), without Luma too
}
