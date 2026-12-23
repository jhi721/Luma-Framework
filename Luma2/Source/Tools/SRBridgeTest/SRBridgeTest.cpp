// Runs the 32-bit games' super resolution bridge between two real processes, on WARP: this client (Win32, as the games) with Core's
// D3D11SRBridge.cpp, and the x64 Luma-Upscaler.exe next to it, drawing with FSR 3. "Run.cmd" builds and runs it. The exit code is the
// failure count.

#include <cmath>
#include <cstdio>
#include <string>

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>
#include <tlhelp32.h>

// The session's insides are in its source
#include "Effects/SuperResolution/D3D11/D3D11SRBridge.cpp"

using namespace Luma::Effects::SR;
using Microsoft::WRL::ComPtr;

// ---- Core's services ----

namespace {
int failures = 0;
Luma::Shaders::D3D11::Live copy_depth;

#define CHECK(condition) Check(bool(condition), #condition, __LINE__)

void Check(bool condition, const char* text, int line)
{
   std::printf("%s %s (line %d)\n", condition ? "  ok  " : "FAILED", text, line);
   failures += condition ? 0 : 1;
}
} // namespace

void Luma::Log::Write(Level level, std::string_view message)
{
   std::printf("log %d: %.*s\n", int(level), int(message.size()), message.data());
}

std::filesystem::path Luma::System::Modules::GetSelfDirectory()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   return std::filesystem::path(path).parent_path();
}

namespace Luma::Notifications {
void Assert(std::string_view expression, std::string_view, const char*, int)
{
   std::printf("assert: %.*s\n", int(expression.size()), expression.data());
}
} // namespace Luma::Notifications

bool Luma::System::Modules::IsWine() { return false; }

const Luma::Shaders::D3D11::Live* Luma::Resources::Database::D3D11::GetShader(ID3D11Device*, uint64_t) { return &copy_depth; }

// ---- The scene ----

namespace {
struct Scene
{
   ID3D11Device* device;
   ID3D11DeviceContext* context;
   UINT width, height, output_width, output_height;
   ComPtr<ID3D11Texture2D> color, depth, mvs, output, exposure, reactive, transparency;

   ComPtr<ID3D11Texture2D> Create(UINT w, UINT h, DXGI_FORMAT format, UINT bind, const void* data, UINT pixel_size)
   {
      const D3D11_TEXTURE2D_DESC desc = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
      const D3D11_SUBRESOURCE_DATA initial = {data, w * pixel_size, 0};
      ComPtr<ID3D11Texture2D> texture;
      if (FAILED(device->CreateTexture2D(&desc, data ? &initial : nullptr, &texture)))
         CHECK(!"CreateTexture2D");
      return texture;
   }

   // A horizontal gray gradient with values above 1, green outside the area (what a dynamic resolution doesn't draw)
   Scene(ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height, UINT output_width, UINT output_height, UINT area_width, UINT area_height)
       : device(device), context(context), width(width), height(height), output_width(output_width), output_height(output_height)
   {
      using namespace DirectX::PackedVector;
      std::vector<XMHALF4> pixels(width * height);
      for (UINT y = 0; y < height; ++y)
         for (UINT x = 0; x < width; ++x)
         {
            const float value = GetValue((x + 0.5f) / area_width);
            pixels[y * width + x] = x < area_width && y < area_height ? XMHALF4(value, value, value, 1.f) : XMHALF4(0.f, 50.f, 0.f, 1.f);
         }
      color = Create(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, pixels.data(), 8);
      const std::vector<uint32_t> depths(width * height, 0x00800000); // 0.5
      depth = Create(width, height, DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL, depths.data(), 4);
      const std::vector<uint32_t> zeros(width * height, 0);
      mvs = Create(width, height, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, zeros.data(), 4);
      reactive = Create(width, height, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, zeros.data(), 1);
      transparency = Create(width, height, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, zeros.data(), 1);
      output = Create(output_width, output_height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
      const float one = 1.f;
      exposure = Create(1, 1, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, &one, 4);
   }

   static float GetValue(float u) { return 0.1f + 2.f * u; }

   // The largest difference of the output from the gradient, away from its borders
   float GetError() const
   {
      D3D11_TEXTURE2D_DESC desc;
      output->GetDesc(&desc);
      desc.BindFlags = 0;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Texture2D> staging;
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
         return INFINITY;
      context->CopyResource(staging.Get(), output.Get());
      if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
         return INFINITY;
      float error = 0.f;
      for (UINT y = 16; y < output_height - 16; ++y)
         for (UINT x = 16; x < output_width - 16; ++x)
         {
            const auto* pixel = reinterpret_cast<const DirectX::PackedVector::HALF*>(static_cast<const std::byte*>(mapped.pData) + y * mapped.RowPitch + x * 8);
            const float expected = GetValue((x + 0.5f) / output_width);
            for (int c = 0; c < 3; ++c)
            {
               const float difference = std::abs(DirectX::PackedVector::XMConvertHalfToFloat(pixel[c]) - expected);
               error = difference <= error ? error : difference; // Keeps a NaN
            }
         }
      context->Unmap(staging.Get(), 0);
      std::printf("       largest error %f\n", error);
      return error;
   }
};

bool DrawFrames(Bridge::State& state, const Scene& scene, UINT area_width, UINT area_height, bool dynamic, int frames)
{
   SettingsData settings;
   settings.output_width = scene.output_width;
   settings.output_height = scene.output_height;
   settings.render_width = area_width;
   settings.render_height = area_height;
   settings.dynamic_resolution = dynamic;
   if (!Bridge::UpdateSettings(state, scene.context, settings))
      return false;
   const DrawInputs<ID3D11Resource> inputs = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), scene.depth.Get(), scene.exposure.Get(), scene.reactive.Get(), scene.transparency.Get()};
   static uint64_t frame_index = 0;
   for (int i = 0; i < frames; ++i)
   {
      DrawParams params;
      params.render_width = area_width;
      params.render_height = area_height;
      params.mvs_scale = {float(area_width), float(area_height)};
      params.vert_fov = 1.f;
      params.pre_exposure = 1.f;
      params.frame_index = frame_index++;
      params.reset = i == 0;
      if (!Bridge::Evaluate(state, scene.context, inputs, params))
         return false;
   }
   return true;
}

bool WaitUntilReady(Bridge::Session& session, ID3D11Device* device)
{
   const ULONGLONG start = GetTickCount64();
   while (!Bridge::Reconnect(session, device))
   {
      if (GetTickCount64() - start > 30000)
         return false;
      Sleep(16);
   }
   std::printf("       ready after %llu ms\n", GetTickCount64() - start);
   return true;
}

DWORD FindHelperOf(DWORD parent)
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
   DWORD found = 0;
   for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry))
      if (entry.th32ParentProcessID == parent && _wcsicmp(entry.szExeFile, L"Luma-Upscaler.exe") == 0)
         found = entry.th32ProcessID;
   CloseHandle(snapshot);
   return found;
}

// A game that dies while its helper is starting: the job takes the helper with it
void TestDeadGame()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   std::wstring args = std::format(L"\"{}\" game", path);
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION game = {};
   const bool started = CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &game);
   CHECK(started);
   if (!started)
      return;
   DWORD helper = 0;
   for (int i = 0; i < 2000 && !helper; ++i, Sleep(5))
      helper = FindHelperOf(game.dwProcessId);
   CHECK(helper);
   const HANDLE process = helper ? OpenProcess(SYNCHRONIZE, FALSE, helper) : nullptr;
   TerminateProcess(game.hProcess, 1);
   CHECK(process && WaitForSingleObject(process, 2000) == WAIT_OBJECT_0);
   if (process)
      CloseHandle(process);
   CloseHandle(game.hThread);
   CloseHandle(game.hProcess);
}
} // namespace

int main(int argc, char**)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
      return 1;
   if (argc > 1) // TestDeadGame's
   {
      const auto session = Bridge::CreateSession(device.Get());
      Sleep(30000);
      return 0;
   }

   static constexpr char COPY_DEPTH[] = "Texture2D<float> s : register(t0); RWTexture2D<float> t : register(u0);"
                                        "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { t[id.xy] = s.Load(int3(id.xy, 0)); }";
   ComPtr<ID3DBlob> blob;
   ComPtr<ID3D11ComputeShader> shader;
   if (FAILED(D3DCompile(COPY_DEPTH, sizeof(COPY_DEPTH) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, nullptr)) ||
      FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader)))
      return 1;
   copy_depth.object = shader;

   std::printf("Start\n");
   ULONGLONG start = GetTickCount64();
   Bridge::State state;
   state.session = Bridge::CreateSession(device.Get());
   CHECK(GetTickCount64() - start < 1000); // The game doesn't wait
   CHECK(!Bridge::Initialize(state, Type::Fsr3)); // Still starting
   CHECK(WaitUntilReady(*state.session, device.Get()));
   if (!Bridge::Connected(*state.session))
      return failures;
   for (size_t i = 0; i < TYPE_COUNT; ++i)
   {
      const auto& provider = state.session->connection->message->providers[i];
      std::printf("       %s: supported %u, %s\n", std::string(GetTypeName(Type(i))).c_str(), provider.supported, provider.version);
   }
   CHECK(Bridge::Initialize(state, Type::Fsr3));

   std::printf("Upscaling, every input\n");
   Scene scene(device.Get(), context.Get(), 320, 180, 640, 360, 320, 180);
   CHECK(DrawFrames(state, scene, 320, 180, false, 8));
   CHECK(scene.GetError() < 0.05f);
   CHECK(Bridge::GetJitterPhases(state) == 32); // 8 * 2^2

   std::printf("Resize to native\n");
   scene = Scene(device.Get(), context.Get(), 480, 270, 480, 270, 480, 270);
   CHECK(DrawFrames(state, scene, 480, 270, false, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Dynamic resolution\n");
   scene = Scene(device.Get(), context.Get(), 640, 360, 640, 360, 400, 224);
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Lost helper\n");
   TerminateProcess(state.session->connection->process.Get(), 1);
   WaitForSingleObject(state.session->connection->process.Get(), 1000);
   CHECK(!Bridge::Connected(*state.session));
   start = GetTickCount64();
   CHECK(!DrawFrames(state, scene, 400, 224, true, 1));
   CHECK(GetTickCount64() - start < 1000);
   CHECK(WaitUntilReady(*state.session, device.Get()));
   CHECK(Bridge::Initialize(state, Type::Fsr3));
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Shutdown\n");
   start = GetTickCount64();
   Bridge::ReleaseResources(state);
   CHECK(!FindHelperOf(GetCurrentProcessId()));
   std::printf("       %llu ms\n", GetTickCount64() - start);

   std::printf("Dead game\n");
   TestDeadGame();

   if (failures)
      std::printf("%d failed\n", failures);
   else
      std::printf("All passed\n");
   return failures;
}
