// A 32 bit D3D9 game on DXVK's d3d9.dll: a scene drawn to a float target, which the last draw samples. Luma's dll is loaded before, as DXVK would load
// it from the game's folder. Check.py reads the frames through the dev MCP. The bytecode goes to "ScenePS.dxso" and "FinalPS.dxso".
// Usage: Dxvk9Test.exe <Luma's dll> [hdr|indexed|software]. Runs until its stdin closes. With "indexed" the scene's color is a constant that the vertex shader
// indexes, and its pixel shader has a bool. With "software" the device has software vertex processing, the scene's vertex shader has a bool too, and the last draw's
// is the one that indexes. With "constants <frames>" all draws have constants of their own, which the module compares with what it reads
// for each (Constants.hpp): it prints the counts, and ends. A "t" in stdin prints the back buffer's first texel.
// With "hdr": a scene above 1 goes through two 8 bit targets, by a draw and a StretchRect, to the back buffer. A "b" in stdin makes the window borderless
// at the desktop's size, an "f" exclusive fullscreen in the desktop's mode, a "w" the window it was: the client area after each is printed. With VK_LAYER_LUMA_present, its surface has HDR.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
#include "Constants.hpp"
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

bool flips : register(b0);
float4 TintPS(float4 tint : TEXCOORD1) : COLOR
{
   if (flips) // With ?: it would be a float constant too
      return tint.bgra;
   return tint * color;
}

float4 rows[235] : register(c0); // As the bones of UE3 end. All 256 would leave no register for the literal below
static const float SMALL = 1e-20; // The constants are read, the triangle stays where it is
float4 PlainVS(float4 position : POSITION, inout float2 uv : TEXCOORD0) : POSITION
{
   return position + (rows[0] + rows[1] + rows[2] + rows[3] + rows[4] + rows[5] + rows[6] + rows[7] + rows[8] + rows[9]) * SMALL;
}
float4 SkinnedVS(float4 position : POSITION, inout float2 uv : TEXCOORD0) : POSITION
{
   return position + (rows[0] + rows[1] + rows[2] + rows[3] + rows[6 + int(uv.x) * 3] + rows[231] + rows[233] + rows[234]) * SMALL;
}
float4 TintVS(float4 position : POSITION, inout float2 uv : TEXCOORD0, out float4 tint : TEXCOORD1) : POSITION
{
   tint = rows[231 + int(position.z * 4.0)]; // c233
   return position;
}
float4 FlipVS(float4 position : POSITION, inout float2 uv : TEXCOORD0, out float4 tint : TEXCOORD1) : POSITION
{
   if (flips)
      tint = rows[1];
   else
      tint = color;
   return position;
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
   const HRESULT result = D3DCompile(SHADERS.data(), SHADERS.size(), nullptr, nullptr, nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (errors)
      printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
   Check(result, entry);
   std::ofstream(std::string(entry) + ".dxso", std::ios::binary).write(static_cast<const char*>(code->GetBufferPointer()), std::streamsize(code->GetBufferSize()));
   return code;
}

constexpr float TRIANGLE[][6] = {{-1.f, 1.f, 0.5f, 1.f, 0.f, 0.f}, {3.f, 1.f, 0.5f, 1.f, 2.f, 0.f}, {-1.f, -3.f, 0.5f, 1.f, 0.f, 2.f}};

// DXVK writes the constants of the next frames while the GPU still draws the last ones, so its memory goes round many times
int TestConstants(const char* module, uint32_t frames, IDirect3DDevice9* device, IDirect3DPixelShader9* pixel_shader, IDirect3DSurface9* target)
{
   using DrawConstants::DRAWS;
   ComPtr<IDirect3DVertexBuffer9> triangles; // All the same: the module has the draw's number from the one it draws
   Check(device->CreateVertexBuffer(DRAWS * sizeof(TRIANGLE), D3DUSAGE_WRITEONLY, D3DFVF_XYZW | D3DFVF_TEX1, D3DPOOL_DEFAULT, &triangles, nullptr), "CreateVertexBuffer");
   std::byte* vertices = nullptr;
   Check(triangles->Lock(0, 0, reinterpret_cast<void**>(&vertices), 0), "Lock");
   for (uint32_t i = 0; i < DRAWS; i++)
      memcpy(vertices + i * sizeof(TRIANGLE), TRIANGLE, sizeof(TRIANGLE));
   Check(triangles->Unlock(), "Unlock");
   std::array<ComPtr<IDirect3DVertexShader9>, 2> shaders; // Plain, skinned
   for (size_t i = 0; i < shaders.size(); i++)
      Check(device->CreateVertexShader(static_cast<const DWORD*>(Compile(i ? "SkinnedVS" : "PlainVS", "vs_3_0")->GetBufferPointer()), &shaders[i]), "CreateVertexShader");
   for (uint32_t frame = 0; frame < frames; frame++)
   {
      MSG message = {};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      Check(device->BeginScene(), "BeginScene");
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetFVF(D3DFVF_XYZW | D3DFVF_TEX1);
      device->SetStreamSource(0, triangles.Get(), 0, sizeof(TRIANGLE[0]));
      device->SetPixelShader(pixel_shader);
      device->SetRenderTarget(0, target);
      for (uint32_t draw = frame * DRAWS; draw < (frame + 1) * DRAWS; draw++)
      {
         const auto set = [&](uint32_t first, uint32_t count) {
            std::array<std::array<float, 4>, 10> values = {};
            for (uint32_t i = 0; i < count; i++)
               values[i] = DrawConstants::GetValue(draw, first + i);
            device->SetVertexShaderConstantF(first, values[0].data(), count);
         };
         if (DrawConstants::GetSetter(draw, 0) == draw)
         {
            set(0, 4);
            set(6, 4);
            set(230, 5);
         }
         if (DrawConstants::GetSetter(draw, 4) == draw)
         {
            set(4, 2);
            device->SetPixelShaderConstantF(5, DrawConstants::GetValue(draw, 5 + DrawConstants::PIXEL).data(), 1);
         }
         device->SetVertexShader(shaders[DrawConstants::IsSkinned(draw)].Get());
         Check(device->DrawPrimitive(D3DPT_TRIANGLELIST, draw % DRAWS * 3, 1), "DrawPrimitive");
      }
      Check(device->EndScene(), "EndScene");
      Check(device->Present(nullptr, nullptr, nullptr, nullptr), "Present");
   }
   ComPtr<IDirect3DQuery9> drawn;
   Check(device->CreateQuery(D3DQUERYTYPE_EVENT, &drawn), "CreateQuery");
   Check(drawn->Issue(D3DISSUE_END), "Issue");
   while (drawn->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE)
      SwitchToThread();
   DrawConstants::Result result;
   const auto get = reinterpret_cast<void (*)(DrawConstants::Result*)>(GetProcAddress(LoadLibraryA(module), "LumaReadbackConstants"));
   Check(get ? S_OK : E_FAIL, "LumaReadbackConstants");
   get(&result);
   printf("set %u draws\nread %llu draws, %llu failed, %llu wrong, %llu from copies, %llu from mapped memory\n", frames * DRAWS, result.draws, result.failed, result.wrong, result.from_copies, result.from_mapped);
   if (*result.error)
      printf("constants not found: %s\n", result.error);
   if (result.wrong)
      printf("draw %u: %.0f %.0f %.0f %.0f instead of %.0f %.0f %.0f %.0f\n", result.first_wrong, result.read[0], result.read[1], result.read[2], result.read[3], result.set[0], result.set[1], result.set[2], result.set[3]);
   const UINT failures = (result.draws != frames * DRAWS) + (result.failed != 0) + (result.wrong != 0);
   printf("%u failures\n", failures);
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), failures); // As main does
   return 0;
}
} // namespace

int main(int argc, char** argv)
{
   RequireGpuLock();
   const std::string_view mode_name = argc > 2 ? argv[2] : "";
   const bool hdr = mode_name == "hdr", software = mode_name == "software", indexed = mode_name == "indexed" || software, constants = mode_name == "constants" && argc == 4;
   Check((argc == 2 || hdr || indexed || constants) && LoadLibraryA(argv[1]) ? S_OK : HRESULT_FROM_WIN32(GetLastError()), "Luma's dll");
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
      .PresentationInterval = constants ? D3DPRESENT_INTERVAL_IMMEDIATE : D3DPRESENT_INTERVAL_ONE};
   ComPtr<IDirect3DDevice9> device;
   Check(direct3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, software ? D3DCREATE_SOFTWARE_VERTEXPROCESSING : D3DCREATE_HARDWARE_VERTEXPROCESSING, &parameters, &device), "CreateDevice");

   const ComPtr<ID3DBlob> vertex_code = Compile("FullscreenVS", "vs_3_0"), scene_code = Compile("ScenePS", "ps_3_0"), final_code = Compile("FinalPS", "ps_3_0");
   ComPtr<IDirect3DVertexShader9> vertex_shader, flip_shader;
   ComPtr<IDirect3DPixelShader9> scene_shader, final_shader;
   Check(device->CreateVertexShader(static_cast<const DWORD*>(vertex_code->GetBufferPointer()), &vertex_shader), "CreateVertexShader");
   Check(device->CreatePixelShader(static_cast<const DWORD*>(scene_code->GetBufferPointer()), &scene_shader), "CreatePixelShader");
   Check(device->CreatePixelShader(static_cast<const DWORD*>(final_code->GetBufferPointer()), &final_shader), "CreatePixelShader");

   if (indexed)
   {
      Check(device->CreateVertexShader(static_cast<const DWORD*>(Compile("TintVS", "vs_3_0")->GetBufferPointer()), &vertex_shader), "CreateVertexShader");
      Check(device->CreatePixelShader(static_cast<const DWORD*>(Compile("TintPS", "ps_3_0")->GetBufferPointer()), &scene_shader), "CreatePixelShader");
      Check(device->CreateVertexShader(static_cast<const DWORD*>(Compile("FlipVS", "vs_3_0")->GetBufferPointer()), &flip_shader), "CreateVertexShader");
   }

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

   if (constants)
      return TestConstants(argv[1], strtoul(argv[3], nullptr, 10), device.Get(), scene_shader.Get(), scene.surface.Get());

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
      device->SetVertexShader(software ? flip_shader.Get() : vertex_shader.Get());
      device->SetPixelShader(scene_shader.Get());
      device->SetPixelShaderConstantF(5, scene_color, 1);
      if (indexed)
      {
         // Its rows are told apart by their blue
         for (UINT i = 0; i < 235; i++)
            device->SetVertexShaderConstantF(i, std::array{1.f, 0.5f, float(i) / 256.f, 1.f}.data(), 1);
      }
      draw({}, scene.surface.Get());
      device->SetVertexShader(vertex_shader.Get());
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
