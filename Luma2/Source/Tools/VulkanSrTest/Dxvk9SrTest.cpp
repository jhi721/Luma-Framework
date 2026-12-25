// A 32 bit D3D9 "game" on DXVK's d3d9.dll with the scene and the TAA of VulkanSrTest.cpp, for Luma's super resolution through the 64 bit helper. DXVK
// records, submits and presents on threads of its own, a few frames after the app. Luma's dll is loaded before, as DXVK would load it from the game's folder.
// Usage: Dxvk9SrTest.exe <the provider it must get> <the module's vulkan-1.dll> <DXVK's major version>. With LUMA_TEST_HELPER the helper fails (see Run.py).

#include <array>
#include <cstdio>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Frames.hpp"
#include "Steps.hpp"

using Microsoft::WRL::ComPtr;

namespace {
constexpr Size RENDER = {640, 360}, OUTPUT = {1280, 720};
constexpr auto INTZ = D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z')); // A depth that shaders read, as games have it

void Require(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   printf("FAILED: %s (0x%08X)\n", what, uint32_t(result));
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 1); // Nothing more goes to a device that may be lost
}

struct Target
{
   ComPtr<IDirect3DTexture9> texture;
   ComPtr<IDirect3DSurface9> surface;
};

struct Game
{
   ComPtr<IDirect3D9> direct3d;
   D3DPRESENT_PARAMETERS parameters = {};
   ComPtr<IDirect3DDevice9> device;
   ComPtr<IDirect3DVertexShader9> vertex_shader;
   ComPtr<IDirect3DPixelShader9> scene_shader, reference_shader, taa_shader, marker_shader;
   Target color, motion, depth, resolved, reference;
   ComPtr<IDirect3DSurface9> back_buffer;
   ComPtr<IDirect3DQuery9> query;

   ComPtr<ID3DBlob> Compile(const char* entry, const char* profile) const
   {
      ComPtr<ID3DBlob> code, errors;
      const HRESULT result = D3DCompileFromFile(L"Scene9.hlsl", nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
      if (FAILED(result) && errors)
         printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
      Require(result, entry);
      return code;
   }

   ComPtr<IDirect3DPixelShader9> CreatePixelShader(const char* entry) const
   {
      ComPtr<IDirect3DPixelShader9> shader;
      Require(device->CreatePixelShader(static_cast<const DWORD*>(Compile(entry, "ps_3_0")->GetBufferPointer()), &shader), entry);
      return shader;
   }

   Target CreateTarget(Size size, D3DFORMAT format, DWORD usage = D3DUSAGE_RENDERTARGET) const
   {
      Target target;
      Require(device->CreateTexture(size.width, size.height, 1, usage, format, D3DPOOL_DEFAULT, &target.texture, nullptr), "CreateTexture");
      Require(target.texture->GetSurfaceLevel(0, &target.surface), "GetSurfaceLevel");
      return target;
   }

   // What a reset needs to be gone
   void CreateTargets()
   {
      color = CreateTarget(RENDER, D3DFMT_A16B16G16R16F);
      motion = CreateTarget(RENDER, D3DFMT_G16R16F);
      depth = CreateTarget(RENDER, INTZ, D3DUSAGE_DEPTHSTENCIL);
      resolved = CreateTarget(OUTPUT, D3DFMT_A16B16G16R16F);
      reference = CreateTarget(OUTPUT, D3DFMT_A16B16G16R16F);
      Require(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buffer), "GetBackBuffer");
      Require(device->CreateQuery(D3DQUERYTYPE_EVENT, &query), "CreateQuery");
   }

   void ReleaseTargets()
   {
      device->SetTexture(0, nullptr);
      device->SetRenderTarget(0, back_buffer.Get());
      device->SetRenderTarget(1, nullptr);
      device->SetDepthStencilSurface(nullptr);
      color = motion = depth = resolved = reference = {};
      back_buffer.Reset();
      query.Reset();
   }

   void CreateDevice()
   {
      Require(direct3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, parameters.hDeviceWindow, D3DCREATE_HARDWARE_VERTEXPROCESSING, &parameters, &device), "CreateDevice");
      Require(device->CreateVertexShader(static_cast<const DWORD*>(Compile("FullscreenVS", "vs_3_0")->GetBufferPointer()), &vertex_shader), "CreateVertexShader");
      scene_shader = CreatePixelShader("ScenePS");
      reference_shader = CreatePixelShader("ReferencePS");
      taa_shader = CreatePixelShader("TaaPS");
      marker_shader = CreatePixelShader("MarkerPS");
      CreateTargets();
   }

   // The last reference: DXVK destroys its Vulkan device
   void DestroyDevice()
   {
      ReleaseTargets();
      device->SetVertexShader(nullptr);
      device->SetPixelShader(nullptr);
      vertex_shader.Reset();
      scene_shader = reference_shader = taa_shader = marker_shader = nullptr;
      const ULONG references = device.Reset();
      Report(references == 0, "the device's last reference", std::to_string(references) + " are left");
   }

   void Reset()
   {
      ReleaseTargets();
      Require(device->Reset(&parameters), "Reset");
      CreateTargets();
   }

   // Until the GPU did all of it, and DXVK's threads the presents
   void Finish() const
   {
      Require(query->Issue(D3DISSUE_END), "Issue");
      HRESULT result = S_FALSE;
      while ((result = query->GetData(nullptr, 0, D3DGETDATA_FLUSH)) == S_FALSE)
         Sleep(0);
      Require(result, "GetData");
   }

   void Draw(const Target& target, IDirect3DPixelShader9* shader, Size size, float jitter_x, float jitter_y, float time, const RECT* scissor = nullptr)
   {
      constexpr float TRIANGLE[][4] = {{-1.f, 1.f, 0.5f, 1.f}, {3.f, 1.f, 0.5f, 1.f}, {-1.f, -3.f, 0.5f, 1.f}};
      const float constants[][4] = {{float(size.width), float(size.height), jitter_x, jitter_y}, {time, 0.f, 0.f, 0.f}, {MARKER[0], MARKER[1], MARKER[2], MARKER[3]}};
      Require(device->SetRenderTarget(0, target.surface.Get()), "SetRenderTarget"); // The scissor is all of it then
      device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor != nullptr);
      if (scissor)
         device->SetScissorRect(scissor);
      device->SetPixelShader(shader);
      device->SetPixelShaderConstantF(0, constants[0], UINT(std::size(constants)));
      Require(device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, TRIANGLE, sizeof(TRIANGLE[0])), "DrawPrimitiveUP");
   }

   void Read(const Target& target, std::vector<uint16_t>& halves) const
   {
      ComPtr<IDirect3DSurface9> read;
      Require(device->CreateOffscreenPlainSurface(OUTPUT.width, OUTPUT.height, D3DFMT_A16B16G16R16F, D3DPOOL_SYSTEMMEM, &read, nullptr), "CreateOffscreenPlainSurface");
      Require(device->GetRenderTargetData(target.surface.Get(), read.Get()), "GetRenderTargetData");
      D3DLOCKED_RECT locked = {};
      Require(read->LockRect(&locked, nullptr, D3DLOCK_READONLY), "LockRect");
      const size_t row = size_t(OUTPUT.width) * 4;
      halves.resize(row * OUTPUT.height);
      for (uint32_t y = 0; y < OUTPUT.height; y++)
         memcpy(&halves[row * y], static_cast<const char*>(locked.pBits) + size_t(y) * locked.Pitch, row * sizeof(uint16_t));
      read->UnlockRect();
   }
};
} // namespace

int main(int argc, char** argv)
{
   RequireGpuLock();
   const std::string provider = argc == 3 ? argv[1] : "";
   const HMODULE luma = argc == 3 ? LoadLibraryA(argv[2]) : nullptr;
   if (!luma)
      Fail("usage: <provider> <the module's vulkan-1.dll> <DXVK's major version>", GetLastError());
   const auto is_ready = reinterpret_cast<bool (*)()>(GetProcAddress(luma, "LumaSrTestReady"));
   const auto set_step = reinterpret_cast<void (*)(int, int)>(GetProcAddress(luma, "LumaSrTestStep"));
   const auto queue_frame = reinterpret_cast<void (*)(float, float, bool, uint32_t, uint32_t)>(GetProcAddress(luma, "LumaSrTestQueueFrame"));
   const auto get_errors = reinterpret_cast<const char* (*)(const char*)>(GetProcAddress(luma, "LumaSrTestErrors"));
   const auto get_provider = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaSrTestProvider"));
   const auto get_status = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaSrTestStatus"));
   if (!is_ready || !set_step || !queue_frame || !get_errors || !get_provider || !get_status)
      Fail("the module isn't this test's", 0);
   char helper[32] = {};
   const bool tests_helper = GetEnvironmentVariableA("LUMA_TEST_HELPER", helper, DWORD(std::size(helper))) != 0;
   PrepareHelperFiles();

   Game game;
   // DXVK's, from the app's folder
   const HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
   if (const auto create = d3d9 ? reinterpret_cast<decltype(&Direct3DCreate9)>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr)
      game.direct3d.Attach(create(D3D_SDK_VERSION));
   Require(game.direct3d ? S_OK : E_FAIL, "Direct3DCreate9");
   const HWND window = CreateAppWindow(L"Luma DXVK D3D9 SR test", OUTPUT.width, OUTPUT.height);
   SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
   game.parameters = {.BackBufferWidth = OUTPUT.width,
      .BackBufferHeight = OUTPUT.height,
      .BackBufferFormat = D3DFMT_X8R8G8B8,
      .BackBufferCount = 1,
      .SwapEffect = D3DSWAPEFFECT_DISCARD,
      .hDeviceWindow = window,
      .Windowed = TRUE,
      .PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE};
   game.CreateDevice();

   std::vector<uint16_t> output_halves, reference_halves;
   Buffer output, reference;
   int frame_index = 0;
   bool upscales = false; // Every scene drawn from now on is the module's
   double longest = 0.; // Of the app's thread, in milliseconds
   // `reads`: with the reference, read back, and all of DXVK's threads done with it
   const auto draw_frame = [&](bool presents, bool reads) {
      LARGE_INTEGER frequency, before, after;
      QueryPerformanceFrequency(&frequency);
      QueryPerformanceCounter(&before);
      PumpMessages();
      const int phase = frame_index % 32 + 1;
      const float jitter_x = Halton(phase, 2) - 0.5f, jitter_y = Halton(phase, 3) - 0.5f;
      const float time = float(frame_index % 64); // It starts again before the box leaves
      if (upscales)
         queue_frame(jitter_x, jitter_y, frame_index % 64 == 0, RENDER.width, RENDER.height);
      frame_index++;
      IDirect3DDevice9* const device = game.device.Get();
      Require(device->BeginScene(), "BeginScene");
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
      device->SetFVF(D3DFVF_XYZW);
      device->SetVertexShader(game.vertex_shader.Get());
      device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
      device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
      device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
      device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
      device->SetTexture(0, nullptr);
      device->SetRenderState(D3DRS_ZENABLE, TRUE);
      device->SetRenderTarget(0, game.color.surface.Get()); // Not smaller than the depth
      device->SetRenderTarget(1, game.motion.surface.Get());
      Require(device->SetDepthStencilSurface(game.depth.surface.Get()), "SetDepthStencilSurface");
      game.Draw(game.color, game.scene_shader.Get(), RENDER, jitter_x, jitter_y, time);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetRenderTarget(1, nullptr);
      device->SetDepthStencilSurface(nullptr);
      device->SetTexture(0, game.color.texture.Get());
      game.Draw(game.resolved, game.taa_shader.Get(), OUTPUT, 0.f, 0.f, time);
      constexpr RECT MARKER_AREA = {0, 0, LONG(MARKER_SIZE), LONG(MARKER_SIZE)};
      game.Draw(game.resolved, game.marker_shader.Get(), OUTPUT, 0.f, 0.f, time, &MARKER_AREA);
      device->SetTexture(0, nullptr);
      if (reads)
         game.Draw(game.reference, game.reference_shader.Get(), OUTPUT, 0.f, 0.f, time);
      Require(device->EndScene(), "EndScene");
      if (reads)
      {
         game.Read(game.resolved, output_halves);
         game.Read(game.reference, reference_halves);
         output.data = reinterpret_cast<std::byte*>(output_halves.data());
         reference.data = reinterpret_cast<std::byte*>(reference_halves.data());
      }
      if (presents)
         Require(device->Present(nullptr, nullptr, nullptr, nullptr), "Present");
      else // The GPU gets it now
      {
         Require(game.query->Issue(D3DISSUE_END), "Issue");
         game.query->GetData(nullptr, 0, D3DGETDATA_FLUSH);
      }
      if (reads && presents)
         game.Finish();
      QueryPerformanceCounter(&after);
      longest = std::max(longest, double(after.QuadPart - before.QuadPart) * 1000. / double(frequency.QuadPart));
   };
   const auto end = [] {
      printf("%d failures\n", failures);
      fflush(stdout);
      TerminateProcess(GetCurrentProcess(), failures ? 1 : 0); // DXVK 2 and 3 make 0x87A of ExitProcess(0), without Luma too
   };
   const auto wait_for = [&](const char* what, auto&& is_there) {
      const uint64_t start = GetTickCount64();
      while (!is_there() && GetTickCount64() - start < 60000)
      {
         draw_frame(true, false);
         game.Finish();
      }
      Report(is_there(), what);
      if (failures) // The rest would only be its consequences
         end();
   };
   const auto test_frames = [&](const std::string& name) {
      set_step(int(Step::Upscale), 0);
      frame_index = 0;
      longest = 0.;
      for (int i = 0; i < STEP_FRAMES; i++)
         draw_frame(true, i == STEP_FRAMES - 1);
      const Comparison result = Compare(output, reference, OUTPUT, OUTPUT.width, 1.f, 0.f, false);
      const std::string text = std::format("error {:.2f}%, highlights {:.3f}, the longest frame {:.0f} ms", result.error * 100., result.highlights, longest);
      Report(result.invalid == 0, name + ", every value is a color", std::to_string(result.invalid) + " aren't" + result.first_invalid);
      Report(result.marker == 0.f, name + ", what the game draws after it", std::to_string(result.marker));
      Report(result.error < GetMaxError(provider, Step::Upscale) && result.highlights > 0.92 && result.highlights < 1.08, name + ", the upscaled image", text);
      const std::string errors = get_errors(provider.c_str());
      Report(errors.empty(), name + ", the module's checks", errors);
      printf("       %s: %s\n", name.c_str(), text.c_str());
   };
   const auto has_provider = [&] { return get_provider() == provider; };
   const auto recreate = [&] {
      game.CreateDevice();
      // DXVK makes its swapchain at the first present: before, there's no output to upscale to
      Require(game.device->Present(nullptr, nullptr, nullptr, nullptr), "Present");
      game.Finish();
      wait_for("the shaders and the helper of another device", is_ready);
      wait_for("another device, the provider", has_provider);
   };

   set_step(int(Step::Off), 0);
   wait_for("the module's shaders and providers", is_ready);
   draw_frame(true, true);
   const Comparison own = Compare(output, reference, OUTPUT, OUTPUT.width, 1.f, 0.f, false);
   Report(own.invalid == 0 && own.marker == 0.f && own.error > 0.03 && own.error < MAX_OWN_ERROR, "the game's own image", std::format("error {:.2f}%, marker {}", own.error * 100., own.marker));
   if (tests_helper)
   {
      SwapHelper();
      draw_frame(true, false);
   }
   set_step(int(Step::Upscale), 0);
   draw_frame(true, false);
   game.Finish(); // The settings are there after it
   upscales = true;
   if (IsDestroyMode(helper))
   {
      const auto draw = [&](bool presents) {
         draw_frame(presents, false);
         if (presents)
            game.Finish();
      };
      TestDestroyed(helper, get_provider, draw, [&] { game.DestroyDevice(); });
      recreate();
      draw_frame(true, true);
      Report(IsHelperColor(output, OUTPUT), "another device, the helper's image");
   }
   else if (tests_helper)
      TestHelper(helper, output, reference, OUTPUT, get_provider, get_status, [&](bool reads) { draw_frame(true, reads); });
   else
   {
      longest = 0.;
      const uint64_t start = GetTickCount64();
      wait_for("the provider", has_provider);
      Report(longest < MAX_FRAME, "no frame waits for the provider's preparation", std::format("{:.0f} ms", longest));
      printf("       the provider's preparation: %.1f s, the longest frame %.0f ms\n", double(GetTickCount64() - start) / 1000., longest);
      test_frames("640x360 to 1280x720");
      game.Reset();
      test_frames("after a reset");
      game.DestroyDevice();
      recreate();
      test_frames("another device");
   }
   game.DestroyDevice();
   end();
}
