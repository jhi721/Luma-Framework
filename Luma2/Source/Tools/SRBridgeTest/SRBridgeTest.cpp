// Runs the 32-bit games' super resolution bridge between two real processes, on WARP or on the card of LUMA_TEST_GPU (nvidia, amd): this client (Win32, as the games) with Core's
// D3D11SRBridge.cpp, and the x64 Luma-Upscaler.exe next to it, drawing with FSR 3, or XeSS on WARP. "Run.cmd" builds and runs it. The exit code is the
// failure count.

#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>
#include <tlhelp32.h>

// The session's insides are in its source
#include "Effects/SuperResolution/D3D11/D3D11SRBridge.cpp"
#include "System/Modules.hpp"

using namespace Luma::Effects::SR;
using Microsoft::WRL::ComPtr;

// ---- Core's services ----

namespace {
int failures = 0;
bool is_wine = false;
// WARP crashes in its own compiler with a shader of FSR 3 for D3D12
Type tested = Type::Fsr3;
std::mutex log_mutex; // A helper that ends is logged from a thread of its own
std::string game_log;
Luma::Shaders::D3D11::Live copy_depth;

#define CHECK(condition) Check(bool(condition), #condition, __LINE__)

void Check(bool condition, const char* text, int line)
{
   std::printf("%s %s (line %d)\n", condition ? "  ok  " : "FAILED", text, line);
   failures += condition ? 0 : 1;
}

void ClearLog()
{
   const std::scoped_lock lock(log_mutex);
   game_log.clear();
}

bool HasLogged(std::string_view text)
{
   const std::scoped_lock lock(log_mutex);
   return game_log.contains(text);
}
} // namespace

void Luma::Log::Write(Level level, std::string_view message)
{
   std::printf("log %d: %.*s\n", int(level), int(message.size()), message.data());
   const std::scoped_lock lock(log_mutex);
   game_log.append(message).append("\n");
}

std::filesystem::path Luma::System::Modules::GetSelfDirectory()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   return std::filesystem::path(path).parent_path();
}

std::string ReadHelperLog()
{
   std::ifstream file(Luma::System::Modules::GetSelfDirectory() / L"Luma-Upscaler.log");
   return std::string(std::istreambuf_iterator<char>(file), {});
}

namespace Luma::Notifications {
void Assert(std::string_view expression, std::string_view, const char*, int)
{
   std::printf("assert: %.*s\n", int(expression.size()), expression.data());
}
} // namespace Luma::Notifications

bool Luma::System::Modules::IsWine() { return is_wine; }

std::string_view Luma::Resources::Database::GetName(uint64_t key) { return key == Sr::COLOR ? "Color" : "Input"; }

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

// As the module's calls of each frame do. The time is of the longest one.
bool PrepareFrames(Bridge::State& state, ID3D11DeviceContext* context, const SettingsData& settings, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params)
{
   const ULONGLONG start = GetTickCount64();
   ULONGLONG longest = 0;
   std::expected<bool, Refusal> ready = false;
   while (true)
   {
      const ULONGLONG before = GetTickCount64();
      ready = Bridge::Prepare(*state.session, context, state.type, settings, params, inputs);
      longest = std::max(longest, GetTickCount64() - before);
      if (!ready || *ready || !Bridge::Connected(*state.session) || GetTickCount64() - start > 60000)
         break;
      Sleep(16);
   }
   std::printf("       prepared after %llu ms, the longest call %llu ms%s%s\n", GetTickCount64() - start, longest, ready ? "" : ", ", ready ? "" : ready.error().reason.c_str());
   CHECK(longest < 100);
   return ready.value_or(false);
}

bool DrawFrames(Bridge::State& state, const Scene& scene, UINT area_width, UINT area_height, bool dynamic, int frames)
{
   SettingsData settings;
   settings.output_width = scene.output_width;
   settings.output_height = scene.output_height;
   settings.render_width = area_width;
   settings.render_height = area_height;
   settings.dynamic_resolution = dynamic;
   const DrawInputs<ID3D11Resource> inputs = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), scene.depth.Get(), scene.exposure.Get(), scene.reactive.Get(), scene.transparency.Get()};
   const DrawParams first = {.render_width = area_width, .render_height = area_height, .mvs_scale = {float(area_width), float(area_height)}, .vert_fov = 1.f, .pre_exposure = 1.f, .reset = true};
   if (!PrepareFrames(state, scene.context, settings, inputs, first) || !Bridge::UpdateSettings(state, scene.context, settings))
      return false;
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

// Textures that the helper can't take are refused without asking it, and a shader that still compiles isn't a refusal. Neither ends the helper, as a draw it can't do does.
void TestRefusals(Bridge::State& state, Scene& scene)
{
   Bridge::Session& session = *state.session;
   const SettingsData settings = {.output_width = scene.output_width, .output_height = scene.output_height, .render_width = 400, .render_height = 224, .dynamic_resolution = true};
   const DrawParams params = {.render_width = 400, .render_height = 224, .mvs_scale = {400.f, 224.f}, .vert_fov = 1.f, .pre_exposure = 1.f};
   DrawInputs<ID3D11Resource> inputs = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), scene.depth.Get(), scene.exposure.Get(), scene.reactive.Get(), scene.transparency.Get()};
   const auto is_ready = [&] { return Bridge::GetStatus(session).empty() && Bridge::IsPrepared(session, state.type) && !session.connection->preparing; };
   const auto prepare = [&](ID3D11DeviceContext* context) { return Bridge::Prepare(session, context, state.type, settings, params, inputs); };
   const auto draw = [&](ID3D11DeviceContext* context) {
      state.refusal.reset();
      return Bridge::UpdateSettings(state, context, settings) && Bridge::Evaluate(state, context, inputs, params);
   };
   CHECK(is_ready() && prepare(scene.context) == true);

   ComPtr<ID3D11DeviceContext> deferred;
   CHECK(SUCCEEDED(scene.device->CreateDeferredContext(0, &deferred)));
   const auto on_deferred = prepare(deferred.Get());
   CHECK(!on_deferred && !on_deferred.error().can_heal && on_deferred.error().reason.contains("deferred context"));
   CHECK(!draw(deferred.Get()) && state.refusal && state.refusal->reason == on_deferred.error().reason && is_ready());

   D3D11_TEXTURE2D_DESC desc = {};
   scene.color->GetDesc(&desc);
   desc.ArraySize = 2;
   ComPtr<ID3D11Texture2D> layers;
   CHECK(SUCCEEDED(scene.device->CreateTexture2D(&desc, nullptr, &layers)));
   inputs.source_color = layers.Get();
   const auto of_layers = prepare(scene.context);
   CHECK(!of_layers && !of_layers.error().can_heal && of_layers.error().reason == "\"Color\" has 2 layers and 1 samples" && is_ready());
   inputs.source_color = scene.color.Get();

   const ComPtr<ID3D11DeviceChild> shader = std::exchange(copy_depth.object, nullptr);
   CHECK(!draw(scene.context) && !state.refusal && is_ready()); // It still compiles
   copy_depth.object = shader;
   CHECK(draw(scene.context) && !state.refusal);

   // The helper leaves at a draw without textures. It's started again, unless all of its last draws failed.
   for (const bool gives_up : {false, true})
   {
      session.attempts = {};
      for (int i = 0; gives_up && i < 4; i++)
         session.attempts.OnFrameFailed();
      session.connection->message->generation = 0;
      ClearLog();
      CHECK(!draw(scene.context) && !Bridge::Connected(session) && state.refusal.has_value() == gives_up);
      CHECK(HasLogged(std::format("no reply from helper for provider {} (process status 0xb, it couldn't do the draw)", int(tested))));
      CHECK(ReadHelperLog().contains("a draw couldn't be done, it has no provider or no textures"));
      CHECK(Bridge::GetStatus(session) == "Luma-Upscaler.exe isn't running (see Luma.log)");
      if (gives_up)
      {
         CHECK(!state.refusal->can_heal && state.refusal->reason == Bridge::GAVE_UP);
      }
      session.attempts = {};
      Bridge::Reconnect(session, scene.device);
      CHECK(Bridge::GetStatus(session) == "Luma-Upscaler.exe is starting");
      CHECK(WaitUntilReady(session, scene.device) && Bridge::Initialize(state, tested) && DrawFrames(state, scene, 400, 224, true, 1));
   }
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

// What a Vulkan game does: the fences and the textures come from the helper. This client only opens them, in D3D11 as WARP has no Vulkan.
// One that didn't leave in time was terminated: Windows doesn't wait until it's gone, and the driver can take seconds to let one go
bool IsHelperGone()
{
   constexpr ULONGLONG LONGEST = 30000;
   const ULONGLONG start = GetTickCount64();
   while (FindHelperOf(GetCurrentProcessId()) && GetTickCount64() - start < LONGEST)
      Sleep(10);
   std::printf("       gone %llu ms later\n", GetTickCount64() - start);
   return GetTickCount64() - start < LONGEST;
}

void TestHelperCreates(ID3D11Device* device, ID3D11DeviceContext* context)
{
   ComPtr<ID3D11Device5> device5;
   ComPtr<ID3D11DeviceContext4> context4;
   ComPtr<IDXGIDevice> dxgi;
   ComPtr<IDXGIAdapter> adapter;
   DXGI_ADAPTER_DESC adapter_desc = {};
   CHECK(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device5))) && SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context4))) &&
      SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&adapter_desc)));
   Bridge::Process helper;
   CHECK(helper.Launch(adapter_desc.AdapterLuid, nullptr));
   while (!helper.ready && helper.PollStart())
      Sleep(16);
   CHECK(helper.ready);
   if (!helper.ready)
      return;
   Bridge::Message& message = *helper.message;
   const auto is_supported = [&](Type type) { return message.providers[size_t(type)].supported != 0; };
   CHECK(is_supported(Type::Dlss) == (adapter_desc.VendorId == 0x10DE));
   ComPtr<ID3D11Fence> fence, output_fence;
   const auto open = [](uint64_t& value) {
      Bridge::Handle handle(reinterpret_cast<HANDLE>(uintptr_t(value)));
      value = 0;
      return handle;
   };
   CHECK(SUCCEEDED(device5->OpenSharedFence(open(message.fence).Get(), IID_PPV_ARGS(&fence))));
   CHECK(SUCCEEDED(device5->OpenSharedFence(open(message.output_fence).Get(), IID_PPV_ARGS(&output_fence))));
   if (!fence || !output_fence)
      return;

   uint64_t value = 1;
   for (const auto& [width, height] : {std::pair(320u, 180u), std::pair(0u, 0u), std::pair(480u, 270u)})
   {
      constexpr UINT OUTPUT_WIDTH = 640, OUTPUT_HEIGHT = 360;
      if (!width) // A texture D3D11 refuses, it can't be written: the helper says so and lives on
      {
         message.create[0].format = DXGI_FORMAT_BC7_UNORM;
         CHECK(helper.Request(Bridge::Command::Create, 5000) && !message.success);
         message.create[0].format = DXGI_FORMAT_UNKNOWN;
         for (const Type type : {Type::Fsr3, Type::XeSS})
         {
            message.provider = uint32_t(type);
            CHECK(helper.Request(Bridge::Command::Prepare, 5000) && !message.success);
         }
         continue;
      }
      Scene scene(device, context, width, height, OUTPUT_WIDTH, OUTPUT_HEIGHT, width, height);
      const std::vector<float> depths(width * height, 0.5f);
      const ComPtr<ID3D11Texture2D> depth = scene.Create(width, height, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, depths.data(), 4);
      const DrawInputs<ID3D11Resource> own = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), depth.Get(), scene.exposure.Get(), scene.reactive.Get(), scene.transparency.Get()};
      const auto get_own = [&](size_t i) { return static_cast<ID3D11Texture2D*>(own.*Bridge::BINDINGS[i].field); };
      for (size_t i = 0; i < Bridge::TEXTURES; ++i)
      {
         D3D11_TEXTURE2D_DESC desc;
         get_own(i)->GetDesc(&desc);
         message.create[i] = {desc.Width, desc.Height, uint32_t(desc.Format)};
      }
      CHECK(helper.Request(Bridge::Command::Create, 5000) && message.success);
      ComPtr<ID3D11Texture2D> shared[Bridge::TEXTURES], output;
      for (size_t i = 0; i < Bridge::TEXTURES; ++i)
      {
         device5->OpenSharedResource1(open(message.textures[i]).Get(), IID_PPV_ARGS(&shared[i]));
         CHECK(shared[i]);
         if (!shared[i])
            return;
         if (Bridge::BINDINGS[i].usage == InputUsage::Output)
            output = shared[i];
         else
            context->CopyResource(shared[i].Get(), get_own(i));
      }
      message.settings = {.output_width = OUTPUT_WIDTH, .output_height = OUTPUT_HEIGHT, .render_width = width, .render_height = height, .hdr = 1};
      message.frame = {.width = width, .height = height, .scale_x = float(width), .scale_y = float(height), .fov = 1.f, .near_plane = 0.1f, .far_plane = 1000.f, .exposure = 1.f, .delta = 16.f};
      message.provider = uint32_t(Type::Fsr3);
      message.frame.reset = 1;
      CHECK(helper.Request(Bridge::Command::Prepare, 60000) && message.success); // Without the textures of its frames
      const auto draw = [&](Type type, bool draws) {
         message.provider = uint32_t(type);
         context4->Signal(fence.Get(), value);
         context->Flush();
         message.input_value = value;
         ++message.frame_index;
         const bool replied = helper.Request(Bridge::Command::Draw, 30000);
         CHECK(replied && (message.success != 0) == draws);
         if (replied) // Otherwise nobody signals it
            context4->Wait(output_fence.Get(), value + 1);
         value += 2;
         return replied;
      };
      for (int i = 0; i < 8; ++i)
      {
         if (!draw(Type::Fsr3, true))
            return;
      }
      // One the card lacks is refused, which leaves FSR's image, and the helper goes on
      for (const Type type : {Type::Dlss, Type::Fsr4, Type::XeSS})
      {
         if (is_supported(type))
            continue;
         std::printf("       without %s\n", std::string(GetTypeName(type)).c_str());
         if (!draw(type, false))
            return;
      }
      context->CopyResource(scene.output.Get(), output.Get());
      CHECK(scene.GetError() < 0.05f);
   }
}

// "measure": the time of a frame of each provider the card has, whatever helper is next to this program. Of a batch of frames, whose end alone is waited for:
// Windows lets a wait for one frame go on at its timer's pace. The median, as the PC does other things too.
void Measure(Bridge::State& state, ID3D11Device* device, ID3D11DeviceContext* context)
{
   constexpr int BATCHES = 11, FRAMES = 32;
   Scene scene(device, context, 1920, 1080, 3840, 2160, 1920, 1080);
   ComPtr<ID3D11Query> query;
   constexpr D3D11_QUERY_DESC EVENT = {D3D11_QUERY_EVENT, 0};
   CHECK(SUCCEEDED(device->CreateQuery(&EVENT, &query)));
   LARGE_INTEGER frequency, start, end;
   QueryPerformanceFrequency(&frequency);
   for (const Type type : {Type::Dlss, Type::Fsr3, Type::Fsr4, Type::XeSS})
   {
      if (!Bridge::Initialize(state, type))
         continue;
      CHECK(DrawFrames(state, scene, 1920, 1080, false, FRAMES));
      const DrawInputs<ID3D11Resource> inputs = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), scene.depth.Get(), scene.exposure.Get()};
      const DrawParams params = {.render_width = 1920, .render_height = 1080, .mvs_scale = {1920.f, 1080.f}, .vert_fov = 1.f, .pre_exposure = 1.f};
      CHECK(PrepareFrames(state, context, state.settings, inputs, params));
      std::vector<double> times;
      for (int batch = 0; batch < BATCHES; ++batch)
      {
         bool drew = true;
         QueryPerformanceCounter(&start);
         for (int i = 0; drew && i < FRAMES; ++i)
            drew = Bridge::Evaluate(state, context, inputs, params);
         context->End(query.Get());
         while (context->GetData(query.Get(), nullptr, 0, 0) == S_FALSE)
            YieldProcessor();
         QueryPerformanceCounter(&end);
         CHECK(drew);
         times.push_back(double(end.QuadPart - start.QuadPart) * 1000. / double(frequency.QuadPart) / FRAMES);
      }
      std::ranges::sort(times);
      std::printf("measured %s: median %.3f ms, fastest %.3f ms\n", std::string(GetTypeName(type)).c_str(), times[BATCHES / 2], times[0]);
   }
}

// When a helper that failed may start again
void TestAttempts()
{
   Bridge::Attempts attempts;
   CHECK(attempts.CanStart());
   attempts.OnStartFailed();
   CHECK(!attempts.CanStart());
   Bridge::Attempts on_wine;
   is_wine = true;
   CHECK(!on_wine.CanStart());
   is_wine = false;
   CHECK(!on_wine.CanStart()); // Asked once
   Bridge::Attempts after_frames;
   after_frames.OnFrameFailed();
   CHECK(!after_frames.CanStart());
   for (int i = 0; i < 4; i++)
   {
      CHECK(!after_frames.HasGivenUp());
      after_frames.OnFrameFailed();
   }
   CHECK(after_frames.HasGivenUp());
   after_frames.OnFrame();
   CHECK(!after_frames.HasGivenUp());
   Bridge::Attempts of_other;
   of_other.OnOtherVersion();
   CHECK(!of_other.CanStart() && of_other.IsOtherVersion());
}

// One whose end takes long doesn't hold up the game, and no other starts until it's gone
void TestStop()
{
   // Suspended, it doesn't see that it's asked to leave
   const auto stop = [](bool has_request, bool is_terminated) {
      Bridge::Process helper;
      helper.mapping = Bridge::Handle(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Bridge::Message), nullptr));
      helper.message = static_cast<Bridge::Message*>(MapViewOfFile(helper.mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Bridge::Message)));
      helper.request = Bridge::Handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      wchar_t command[] = L"cmd.exe /c exit 8";
      STARTUPINFOW startup = {.cb = sizeof(startup)};
      PROCESS_INFORMATION info = {};
      CHECK(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &info));
      CloseHandle(info.hThread);
      helper.process = Bridge::Handle(info.hProcess);
      helper.pending = has_request;
      HANDLE process = nullptr;
      DuplicateHandle(GetCurrentProcess(), info.hProcess, GetCurrentProcess(), &process, 0, FALSE, DUPLICATE_SAME_ACCESS);
      if (is_terminated)
         TerminateProcess(info.hProcess, ERROR_BROKEN_PIPE);
      const ULONGLONG start = GetTickCount64();
      helper.Stop();
      CHECK(GetTickCount64() - start < 500);
      CHECK(!helper.message && !helper.process.IsValid());
      return Bridge::Handle(process);
   };
   const auto is_ending = [] { return Luma::System::UpscalerProcess::IsEnding(Bridge::CALLER); };
   const auto get_exit_code = [](const Bridge::Handle& process) {
      DWORD code = 0;
      CHECK(WaitForSingleObject(process.Get(), 20'000) == WAIT_OBJECT_0 && GetExitCodeProcess(process.Get(), &code));
      return code;
   };
   {
      const Bridge::Handle process = stop(false, false);
      CHECK(WaitForSingleObject(process.Get(), 0) == WAIT_TIMEOUT && is_ending());
      Bridge::HelperSession<Bridge::Helper> session;
      int starts = 0;
      const auto start = [&](Bridge::Helper&) {
         ++starts;
         return false;
      };
      CHECK(!session.Connect(start) && !starts && session.GetStatus() == "Luma-Upscaler.exe is starting");
      CHECK(session.attempts.CanStart()); // It isn't a failure
      CHECK(get_exit_code(process) == ERROR_TIMEOUT);
      while (is_ending())
         Sleep(1);
      CHECK(!session.Connect(start) && starts == 1 && !session.attempts.CanStart());
   }
   for (const bool is_terminated : {false, true})
   {
      ClearLog();
      const ULONGLONG start = GetTickCount64();
      const Bridge::Handle process = stop(true, is_terminated);
      CHECK(get_exit_code(process) == (is_terminated ? ERROR_BROKEN_PIPE : ERROR_TIMEOUT));
      CHECK(GetTickCount64() - start < 900); // At once
      while (is_ending())
         Sleep(1);
      CHECK(!HasLogged("can't be terminated"));
   }
}

// Its replies are a helper's that isn't there: this process stands for it, or one that has ended
void TestPreparations()
{
   const auto make = [](Bridge::Helper& helper, bool runs, int exit_code = 8) {
      helper.mapping = Bridge::Handle(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Bridge::Message), nullptr));
      helper.message = static_cast<Bridge::Message*>(MapViewOfFile(helper.mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Bridge::Message)));
      helper.request = Bridge::Handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      helper.reply = Bridge::Handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      std::wstring command = std::format(L"cmd.exe /c exit {}", exit_code);
      STARTUPINFOW startup = {.cb = sizeof(startup)};
      PROCESS_INFORMATION info = {};
      CHECK(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | (runs ? CREATE_SUSPENDED : 0), nullptr, nullptr, &startup, &info));
      CloseHandle(info.hThread);
      helper.process = Bridge::Handle(info.hProcess);
      if (!runs)
         WaitForSingleObject(info.hProcess, 5000);
   };
   using enum Bridge::Preparations::Progress;
   constexpr ULONGLONG NOW = 1000000;
   const Bridge::Preparation wanted = {.type = Type::Dlss, .settings = {.output_width = 1280, .output_height = 720}};
   Bridge::Preparation other = wanted;
   other.settings.output_width = 1920;
   {
      Bridge::Preparations preparations;
      Bridge::Helper helper;
      make(helper, true);
      CHECK(preparations.Poll(helper, NOW) == Idle);
      CHECK(preparations.Ask(helper, wanted, {}, NOW) == false && helper.message->command == Bridge::Command::Prepare);
      CHECK(preparations.Poll(helper, NOW + 1) == Busy);
      helper.message->success = 1;
      SetEvent(helper.reply.Get());
      CHECK(preparations.Poll(helper, NOW + 2) == Idle && preparations.Ask(helper, wanted, {}, NOW + 2) == true);
      // Another size is prepared again, and one it can't draw is said once
      CHECK(preparations.Ask(helper, other, {}, NOW + 3) == false && !helper.prepared);
      helper.message->success = 0;
      SetEvent(helper.reply.Get());
      CHECK(preparations.Poll(helper, NOW + 4) == Idle && !preparations.Ask(helper, other, {}, NOW + 4).has_value());
      // Also when another is asked for in between, as by a game that alternates
      CHECK(preparations.Ask(helper, other, {}, NOW + 4) == false);
      SetEvent(helper.reply.Get());
      CHECK(preparations.Poll(helper, NOW + 4) == Idle && preparations.Ask(helper, wanted, {}, NOW + 4) == false);
      helper.message->success = 1;
      SetEvent(helper.reply.Get());
      CHECK(preparations.Poll(helper, NOW + 4) == Idle && !preparations.Ask(helper, other, {}, NOW + 4).has_value() && helper.prepared == wanted);
      helper.prepared.reset();
      // Too long: it's ended, and DLSS isn't tried again
      CHECK(preparations.Ask(helper, wanted, {}, NOW + 5) == false);
      CHECK(preparations.Poll(helper, NOW + 4 + Bridge::PREPARE_TIMEOUT) == Busy);
      CHECK(preparations.Poll(helper, NOW + 5 + Bridge::PREPARE_TIMEOUT) == Lost);
      CHECK(WaitForSingleObject(helper.process.Get(), 5000) == WAIT_OBJECT_0);
      Bridge::Helper next;
      make(next, true);
      const std::expected<bool, std::string> ready = preparations.Ask(next, wanted, {}, NOW + 6);
      CHECK(!ready && ready.error().contains("took over 2 minutes to prepare DLSS"));
      Bridge::Preparation of_fsr = wanted;
      of_fsr.type = Type::Fsr3;
      CHECK(preparations.Ask(next, of_fsr, {}, NOW + 6) == false); // The others are
      TerminateProcess(next.process.Get(), 0);
   }
   Bridge::Preparations preparations;
   for (int i = 0; i < 4; ++i)
   {
      Bridge::Helper helper;
      make(helper, false);
      const std::expected<bool, std::string> ready = preparations.Ask(helper, wanted, {}, NOW);
      if (i < 3)
         CHECK(ready == false && preparations.Poll(helper, NOW) == Lost);
      else
         CHECK(!ready && ready.error().contains("ended 3 times while it prepared DLSS"));
   }
   // Why it ended is in the game's log
   for (const auto& [code, status] : {std::pair(8, "(process status 0x8)"), std::pair(Bridge::EXIT_DEVICE_LOST, "(process status 0xa, its device was lost)"), std::pair(Bridge::EXIT_BAD_DRAW, "(process status 0xb, it couldn't do the draw)")})
   {
      Bridge::Preparations fresh;
      Bridge::Helper helper;
      make(helper, false, code);
      ClearLog();
      CHECK(fresh.Ask(helper, wanted, {}, NOW) == false && fresh.Poll(helper, NOW) == Lost && HasLogged(status));
   }
}

// A game that dies while its helper is starting: the job takes the helper with it. Suspended, as one inside a driver's call: it can't see the end of its game.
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
   const HANDLE process = helper ? OpenProcess(SYNCHRONIZE | PROCESS_SUSPEND_RESUME | PROCESS_TERMINATE, FALSE, helper) : nullptr;
   const auto suspend = reinterpret_cast<LONG(NTAPI*)(HANDLE)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess"));
   CHECK(process && suspend && suspend(process) >= 0);
   TerminateProcess(game.hProcess, 1);
   const ULONGLONG start = GetTickCount64();
   CHECK(process && WaitForSingleObject(process, 30000) == WAIT_OBJECT_0); // NVIDIA's driver took more than 10 seconds to let one go, on a busy PC
   std::printf("       gone after %llu ms\n", GetTickCount64() - start);
   if (process)
   {
      TerminateProcess(process, 1); // What the job left
      CloseHandle(process);
   }
   CloseHandle(game.hThread);
   CloseHandle(game.hProcess);
}
} // namespace

// Null for WARP
ComPtr<IDXGIAdapter1> FindCard()
{
   char name[16] = {};
   GetEnvironmentVariableA("LUMA_TEST_GPU", name, DWORD(std::size(name)));
   const UINT vendor = std::string_view(name) == "nvidia" ? 0x10DE : (std::string_view(name) == "amd" ? 0x1002 : 0);
   ComPtr<IDXGIFactory1> factory;
   ComPtr<IDXGIAdapter1> adapter;
   if (!vendor || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
      return nullptr;
   for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
   {
      DXGI_ADAPTER_DESC1 desc = {};
      if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == vendor)
         return adapter;
   }
   CHECK(!"the card of LUMA_TEST_GPU");
   return nullptr;
}

int main(int argc, char** argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   const ComPtr<IDXGIAdapter1> card = FindCard();
   if (!card)
      tested = Type::XeSS;
   if (failures || FAILED(D3D11CreateDevice(card.Get(), card ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
      return 1;
   const bool measures = argc > 1 && std::string_view(argv[1]) == "measure";
   if (argc > 1 && !measures) // TestDeadGame's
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

   if (measures)
   {
      Bridge::State state;
      state.session = Bridge::CreateSession(device.Get());
      CHECK(WaitUntilReady(*state.session, device.Get()));
      if (Bridge::Connected(*state.session))
         Measure(state, device.Get(), context.Get());
      return failures;
   }

   std::printf("Attempts\n");
   TestAttempts();

   std::printf("Stop\n");
   TestStop();

   std::printf("Preparations\n");
   TestPreparations();

   std::printf("Start\n");
   ULONGLONG start = GetTickCount64();
   Bridge::State state;
   state.session = Bridge::CreateSession(device.Get());
   CHECK(GetTickCount64() - start < 1000); // The game doesn't wait
   CHECK(!Bridge::Initialize(state, tested)); // Still starting
   CHECK(WaitUntilReady(*state.session, device.Get()));
   if (!Bridge::Connected(*state.session))
      return failures;
   for (size_t i = 0; i < TYPE_COUNT; ++i)
   {
      const auto& provider = state.session->connection->message->providers[i];
      std::printf("       %s: supported %u, %s\n", std::string(GetTypeName(Type(i))).c_str(), provider.supported, provider.version);
   }
   CHECK(Bridge::Initialize(state, tested));

   std::printf("Upscaling, every input\n");
   Scene scene(device.Get(), context.Get(), 320, 180, 640, 360, 320, 180);
   CHECK(DrawFrames(state, scene, 320, 180, false, 8));
   CHECK(scene.GetError() < 0.05f);
   CHECK(Bridge::GetJitterPhases(state) == 32); // 8 * 2^2

   std::printf("Resize to native\n");
   scene = Scene(device.Get(), context.Get(), 480, 270, 480, 270, 480, 270);
   CHECK(DrawFrames(state, scene, 480, 270, false, 8));
   CHECK(scene.GetError() < 0.05f);

   // Luma TAA stands in while DLSS is prepared, and a game may tag the masks only for it
   if (Bridge::Initialize(state, Type::Dlss))
   {
      std::printf("Masks that DLSS doesn't read\n");
      CHECK(DrawFrames(state, scene, 480, 270, false, 2));
      const auto& connection = *state.session->connection;
      const DrawInputs<ID3D11Resource> without_masks = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), scene.depth.Get(), scene.exposure.Get()};
      const DrawParams params = {.render_width = 480, .render_height = 270, .vert_fov = 1.f, .pre_exposure = 1.f};
      CHECK(Bridge::Prepare(*state.session, context.Get(), Type::Dlss, state.settings, params, without_masks) == true);
      CHECK(!connection.preparing && !connection.message->textures[5] && !connection.message->textures[6]);
   }
   CHECK(Bridge::Initialize(state, tested));

   std::printf("Dynamic resolution\n");
   scene = Scene(device.Get(), context.Get(), 640, 360, 640, 360, 400, 224);
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Refusals\n");
   TestRefusals(state, scene);

   std::printf("Lost helper\n");
   TerminateProcess(state.session->connection->process.Get(), 1);
   start = GetTickCount64();
   CHECK(WaitForSingleObject(state.session->connection->process.Get(), 30'000) == WAIT_OBJECT_0); // Its memory and GPU objects go first: seconds on a busy PC
   std::printf("       the helper ended after %llu ms\n", GetTickCount64() - start);
   CHECK(!Bridge::Connected(*state.session));
   start = GetTickCount64();
   CHECK(!DrawFrames(state, scene, 400, 224, true, 1));
   CHECK(GetTickCount64() - start < 1000);
   CHECK(WaitUntilReady(*state.session, device.Get()));
   CHECK(Bridge::Initialize(state, tested));
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Shutdown\n");
   ClearLog();
   start = GetTickCount64();
   Bridge::ReleaseResources(state);
   std::printf("       %llu ms\n", GetTickCount64() - start);
   CHECK(GetTickCount64() - start < 500);
   CHECK(IsHelperGone());
   while (Luma::System::UpscalerProcess::IsEnding(Bridge::CALLER))
      Sleep(1);
   CHECK(!HasLogged("took too long to end")); // It left when asked

   std::printf("The helper creates\n");
   TestHelperCreates(device.Get(), context.Get());
   CHECK(IsHelperGone());
   const std::string log = ReadHelperLog();
   CHECK(log.contains("FSR 3 doesn't run, its inputs couldn't be made"));
   CHECK(log.contains("XeSS doesn't run, its inputs couldn't be made")); // The same reason, of another provider

   std::printf("Dead game\n");
   TestDeadGame();

   if (failures)
      std::printf("%d failed\n", failures);
   else
      std::printf("All passed\n");
   return failures;
}
