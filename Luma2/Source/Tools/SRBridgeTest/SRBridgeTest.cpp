// Runs the 32-bit games' super resolution bridge between two real processes, on WARP or on the card of LUMA_TEST_GPU (nvidia, amd): this client (Win32, as the games) with Core's
// D3D11SRBridge.cpp, and the x64 Luma-Upscaler.exe next to it, drawing with FSR 3, or XeSS on WARP. "Run.cmd" builds and runs it. The exit code is the
// failure count.

#include <cmath>
#include <cstdio>
#include <format>
#include <string>

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>
#include <pdh.h>

// The session's insides are in its source
#include "Effects/SuperResolution/D3D11/D3D11SRBridge.cpp"
#include "Common.hpp"

using namespace Luma::Effects::SR;
using Microsoft::WRL::ComPtr;

// ---- Core's services ----

namespace {
// WARP crashes in its own compiler with a shader of FSR 3 for D3D12
Type tested = Type::Fsr3;
Luma::Shaders::D3D11::Live copy_depth;

} // namespace

const Luma::Shaders::D3D11::Live* Luma::Resources::Database::D3D11::GetShader(ID3D11Device*, uint64_t) { return &copy_depth; }

// ---- The scene ----

namespace {
struct Scene
{
   ID3D11Device* device;
   ID3D11DeviceContext* context;
   UINT width, height, output_width, output_height;
   ComPtr<ID3D11Texture2D> color, depth, mvs, output, exposure, reactive, transparency;
   float depth_value = 0.f;

   ComPtr<ID3D11Texture2D> Create(UINT w, UINT h, DXGI_FORMAT format, UINT bind, const void* data, UINT pixel_size)
   {
      const D3D11_TEXTURE2D_DESC desc = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
      const D3D11_SUBRESOURCE_DATA initial = {data, w * pixel_size, 0};
      ComPtr<ID3D11Texture2D> texture;
      if (FAILED(device->CreateTexture2D(&desc, data ? &initial : nullptr, &texture)))
         CHECK(!"CreateTexture2D");
      return texture;
   }

   // `depth_access`: D3D11_BIND_SHADER_RESOURCE for a depth that shaders can read.
   Scene(ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height, UINT output_width, UINT output_height, UINT area_width, UINT area_height, UINT depth_access = 0, float depth_value = 0.5f)
       : device(device), context(context), width(width), height(height), output_width(output_width), output_height(output_height)
   {
      const std::vector<DirectX::PackedVector::XMHALF4> pixels = MakeGradient(width, height, area_width, area_height);
      color = Create(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, pixels.data(), 8);
      this->depth_value = depth_value;
      const std::vector<uint32_t> depths(width * height, uint32_t(std::lround(depth_value * 0xFFFFFF)));
      depth = Create(width, height, DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL | depth_access, depths.data(), 4);
      const std::vector<uint32_t> zeros(width * height, 0);
      mvs = Create(width, height, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, zeros.data(), 4);
      reactive = Create(width, height, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, zeros.data(), 1);
      transparency = Create(width, height, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE, zeros.data(), 1);
      output = Create(output_width, output_height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
      const float one = 1.f;
      exposure = Create(1, 1, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, &one, 4);
   }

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
            const float expected = GetGradient((x + 0.5f) / output_width);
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

// What the helper gets of the depth, which has one value everywhere: of the render area, and nothing outside of it. Without a copy between when shaders can read the game's.
void CheckDepth(const Bridge::State& state, const Scene& scene, UINT area_width, UINT area_height, bool is_read_directly)
{
   const size_t binding = std::ranges::find(Bridge::BINDINGS, &DrawInputs<ID3D11Resource>::depth_buffer, &InputBinding<ID3D11Resource>::field) - Bridge::BINDINGS.begin();
   const Bridge::Surface& surface = state.session->connection->surfaces[binding];
   CHECK((surface.readable_depth == nullptr) == is_read_directly);
   D3D11_TEXTURE2D_DESC desc = {};
   surface.shared->GetDesc(&desc);
   desc.BindFlags = desc.MiscFlags = 0;
   desc.Usage = D3D11_USAGE_STAGING;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   ComPtr<ID3D11Texture2D> staging;
   D3D11_MAPPED_SUBRESOURCE mapped = {};
   if (FAILED(scene.device->CreateTexture2D(&desc, nullptr, &staging)))
   {
      CHECK(!"CreateTexture2D");
      return;
   }
   scene.context->CopyResource(staging.Get(), surface.shared.Get());
   if (FAILED(scene.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
   {
      CHECK(!"Map");
      return;
   }
   size_t wrong = 0;
   for (UINT y = 0; y < desc.Height; ++y)
      for (UINT x = 0; x < desc.Width; ++x)
      {
         const float value = reinterpret_cast<const float*>(static_cast<const std::byte*>(mapped.pData) + size_t(y) * mapped.RowPitch)[x];
         wrong += std::abs(value - (x < area_width && y < area_height ? scene.depth_value : 0.f)) > 1e-4f;
      }
   scene.context->Unmap(staging.Get(), 0);
   CHECK(wrong == 0);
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

// Of a process on its cards, as the Task Manager has it: the only way to see the helper's from here
double GetVideoMemoryMiB(DWORD process)
{
   PDH_HQUERY query = nullptr;
   PDH_HCOUNTER counter = nullptr;
   double sum = 0.;
   const std::wstring path = std::format(L"\\GPU Process Memory(pid_{}_*)\\Dedicated Usage", process);
   if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS)
      return 0.;
   if (PdhAddEnglishCounterW(query, path.c_str(), 0, &counter) == ERROR_SUCCESS && PdhCollectQueryData(query) == ERROR_SUCCESS)
   {
      DWORD size = 0, count = 0;
      PdhGetFormattedCounterArrayW(counter, PDH_FMT_LARGE, &size, &count, nullptr);
      std::vector<std::byte> bytes(size);
      auto* const items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(bytes.data());
      if (size && PdhGetFormattedCounterArrayW(counter, PDH_FMT_LARGE, &size, &count, items) == ERROR_SUCCESS)
         for (DWORD i = 0; i < count; ++i)
            sum += double(items[i].FmtValue.largeValue);
   }
   PdhCloseQuery(query);
   return sum / (1 << 20);
}

// "measure": the time of a frame of each provider the card has, whatever helper is next to this program. Of a batch of frames, whose end alone is waited for:
// Windows lets a wait for one frame go on at its timer's pace. The median, as the PC does other things too.
void Measure(Bridge::State& state, ID3D11Device* device, ID3D11DeviceContext* context)
{
   constexpr int BATCHES = 11, FRAMES = 32;
   Scene scene(device, context, 1920, 1080, 3840, 2160, 1920, 1080, D3D11_BIND_SHADER_RESOURCE);
   ComPtr<ID3D11Query> query;
   constexpr D3D11_QUERY_DESC EVENT = {D3D11_QUERY_EVENT, 0};
   CHECK(SUCCEEDED(device->CreateQuery(&EVENT, &query)));
   LARGE_INTEGER frequency, start, end;
   QueryPerformanceFrequency(&frequency);
   // The textures of this program's own are in both of its numbers
   const auto print_memory = [&](const char* when) {
      context->Flush();
      Sleep(500); // The counters are late
      std::printf("       %s: %.0f MiB here, %.0f MiB in the helper\n", when, GetVideoMemoryMiB(GetCurrentProcessId()), GetVideoMemoryMiB(GetProcessId(state.session->connection->process.Get())));
   };
   print_memory("started");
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
      print_memory("drawing");
      Bridge::ReleaseTextures(*state.session);
      while (!state.session->IsIdle() && Bridge::Connected(*state.session))
         Sleep(1);
      print_memory("released");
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
} // namespace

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
   CheckDepth(state, scene, 320, 180, false);
   scene = Scene(device.Get(), context.Get(), 480, 270, 480, 270, 480, 270, D3D11_BIND_SHADER_RESOURCE);
   CHECK(DrawFrames(state, scene, 480, 270, false, 8));
   CHECK(scene.GetError() < 0.05f);
   CheckDepth(state, scene, 480, 270, true);
   // Another depth, of the same size
   scene = Scene(device.Get(), context.Get(), 480, 270, 480, 270, 480, 270, D3D11_BIND_SHADER_RESOURCE, 0.25f);
   CHECK(DrawFrames(state, scene, 480, 270, false, 1));
   CheckDepth(state, scene, 480, 270, true);
   scene = Scene(device.Get(), context.Get(), 480, 270, 480, 270, 480, 270);
   CHECK(DrawFrames(state, scene, 480, 270, false, 1));
   CheckDepth(state, scene, 480, 270, false);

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

   std::printf("Nothing of it selected\n");
   CheckRelease(*state.session, tested);
   CheckReleaseAfterRefusal(*state.session, [&](Type type) {
      const DrawInputs<ID3D11Resource> inputs = {scene.output.Get(), scene.color.Get(), scene.mvs.Get(), scene.depth.Get(), scene.exposure.Get()};
      SettingsData settings = state.settings;
      settings.output_width = 200;
      settings.output_height = 112;
      return Bridge::Prepare(*state.session, context.Get(), type, settings, {.render_width = 400, .render_height = 224, .vert_fov = 1.f, .pre_exposure = 1.f}, inputs);
   });
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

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

   std::printf("Dead game\n");
   TestDeadGame();

   if (failures)
      std::printf("%d failed\n", failures);
   else
      std::printf("All passed\n");
   return failures;
}
