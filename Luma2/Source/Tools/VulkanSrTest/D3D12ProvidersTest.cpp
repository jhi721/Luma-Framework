// Luma's own code for DLSS and Luma TAA on D3D12: when NGX gives a feature back, when it ends, and which thread makes Luma TAA's pipelines. On WARP, with fakes of
// NGX, of the shaders and of the job queue, whose jobs run when the test says so. It needs no card nor GPU lock. Exit code: the failures.

#include <algorithm>
#include <array>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <nvsdk_ngx.h>
#include <wrl/client.h>

#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/SuperResolution/D3D12/D3D12Dlss.hpp"
#include "Effects/SuperResolution/D3D12/D3D12LumaTaa.hpp"
#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Effects/SuperResolution/NgxUsers.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/Shaders.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "System/JobQueue.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

using namespace Luma;
namespace SR = Effects::SR;
namespace Lifetime = Hooks::Lifetime::D3D12;
using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT SIZE = 64;

struct Ngx
{
   std::set<const void*> features, params; // Alive
   int released = 0, shutdowns = 0;
   int faults = 0; // Released twice, or after the end
   std::thread::id released_on;
};

Ngx ngx;
std::vector<std::function<void()>> jobs; // Waiting
std::array<std::shared_ptr<const Shaders::CompiledShader>, SR::LumaTaa::QUALITY_COUNT> shaders; // Of the native resolution, by quality
int failures = 0;

void Check(bool passed, std::string_view name)
{
   std::printf("  %s %.*s\n", passed ? "ok  " : "FAIL", int(name.size()), name.data());
   failures += passed ? 0 : 1;
}

struct Parameters final : NVSDK_NGX_Parameter
{
   void Set(const char*, unsigned long long) override {}

   void Set(const char*, float) override {}

   void Set(const char*, double) override {}

   void Set(const char*, unsigned int) override {}

   void Set(const char*, int) override {}

   void Set(const char*, ID3D11Resource*) override {}

   void Set(const char*, ID3D12Resource*) override {}

   void Set(const char*, void*) override {}

   NVSDK_NGX_Result Get(const char*, unsigned long long*) const override { return NVSDK_NGX_Result_Fail; }

   NVSDK_NGX_Result Get(const char*, float*) const override { return NVSDK_NGX_Result_Fail; }

   NVSDK_NGX_Result Get(const char*, double*) const override { return NVSDK_NGX_Result_Fail; }

   NVSDK_NGX_Result Get(const char*, unsigned int*) const override { return NVSDK_NGX_Result_Fail; }

   NVSDK_NGX_Result Get(const char*, int* value) const override
   {
      *value = 1; // Available
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result Get(const char*, ID3D11Resource**) const override { return NVSDK_NGX_Result_Fail; }

   NVSDK_NGX_Result Get(const char*, ID3D12Resource**) const override { return NVSDK_NGX_Result_Fail; }

   NVSDK_NGX_Result Get(const char*, void**) const override { return NVSDK_NGX_Result_Fail; }

   void Reset() override {}
};

Parameters parameters[16];
size_t parameter_count = 0;
} // namespace

// ---- NGX, linked into the test ----

extern "C"
{
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Init_with_ProjectID(const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*, ID3D12Device*, const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version)
   {
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown1(ID3D12Device*)
   {
      ngx.shutdowns++;
      ngx.faults += !ngx.features.empty();
      return NVSDK_NGX_Result_Success;
   }

   // Never the same twice
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_AllocateParameters(NVSDK_NGX_Parameter** out)
   {
      *out = &parameters[parameter_count++ % std::size(parameters)];
      ngx.params.insert(*out);
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_GetCapabilityParameters(NVSDK_NGX_Parameter** out) { return NVSDK_NGX_D3D12_AllocateParameters(out); }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_DestroyParameters(NVSDK_NGX_Parameter* params)
   {
      ngx.faults += !ngx.params.erase(params);
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** out)
   {
      *out = reinterpret_cast<NVSDK_NGX_Handle*>(new int); // Never freed: a new one is never at the address of an old one
      ngx.features.insert(*out);
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle* feature)
   {
      ngx.faults += !ngx.features.erase(feature) || ngx.shutdowns;
      ngx.released++;
      ngx.released_on = std::this_thread::get_id();
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_EvaluateFeature_C(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle* feature, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C)
   {
      return ngx.features.contains(feature) ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
   }

   void NVSDK_CONV NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter*, const char*, unsigned int) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter*, const char*, float) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter*, const char*, int) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetD3d12Resource(NVSDK_NGX_Parameter*, const char*, ID3D12Resource*) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetVoidPointer(NVSDK_NGX_Parameter*, const char*, void*) {}
}

// ---- What isn't linked of Luma ----

namespace Luma {
void Log::Write(Level, std::string_view) {}

bool Compatibility::HasGameD3D12Ngx() { return false; }

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view, std::wstring_view, std::wstring_view) { return std::filesystem::current_path(); }

std::filesystem::path System::Modules::GetPath(HMODULE) { return std::filesystem::current_path() / L"Luma.dll"; }

HMODULE System::Modules::GetSelf() { return nullptr; }

void System::Jobs::Queue(std::string, std::function<void()> work, std::function<Outcome()>, Priority) { jobs.push_back(std::move(work)); }

std::optional<Settings::Value> Settings::GetValue(std::string_view) { return std::nullopt; }

int Effects::SR::DlssCommon::SelectPerfQualityMode(NVSDK_NGX_Parameter*, const SettingsData&) { return 0; }

Math::uint2 Effects::SR::DlssCommon::GetCreateSize(const SettingsData& settings) { return {settings.render_width, settings.render_height}; }

int Effects::SR::DlssCommon::BuildCreateFlags(const SettingsData&) { return 0; }

void Effects::SR::DlssCommon::ApplyRuntimeParams(NVSDK_NGX_Parameter*, const SettingsData&) {}

int Effects::SR::DlssCommon::ComputeJitterPhases(const SettingsData&) { return 8; }

const SR::Options& Effects::SR::GetOptions()
{
   static const Options options = {.enable = true};
   return options;
}

void Shaders::Files::AddCustom(const CustomShader&) {}

std::shared_ptr<Shaders::Store> Shaders::GetStore(Device) { return {std::shared_ptr<void>(), reinterpret_cast<Store*>(&shaders)}; }

// The index is the quality
std::optional<uint32_t> Resources::Database::Find(uint64_t hash)
{
   for (uint32_t quality = 0; quality < shaders.size(); quality++)
   {
      if (SR::LumaTaa::GetShaderHash({.luma_taa_quality = quality}) == hash)
         return quality;
   }
   return std::nullopt;
}

Resources::Database::ShaderState Resources::Database::GetShader(const Shaders::Store&, uint32_t index) { return {.compiled = shaders[index]}; }

void Resources::Database::D3D12::NamePipeline(ID3D12PipelineState*, uint64_t) {}
} // namespace Luma

namespace {
// Luma's lists, as the hooks follow them
struct Gpu
{
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> gate; // The GPU waits at it
   UINT64 opened = 0;
   SR::DrawInputs<ID3D12Resource> inputs;
   ComPtr<ID3D12Resource> textures[4];

   Gpu()
   {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter> adapter;
      CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
      factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
      D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
      const D3D12_COMMAND_QUEUE_DESC desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
      device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue));
      device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate));
      device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
      constexpr std::array FORMATS = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
      for (size_t i = 0; i < FORMATS.size(); i++)
      {
         constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
         const bool is_output = i == 3;
         const D3D12_RESOURCE_DESC texture = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = SIZE, .Height = SIZE, .DepthOrArraySize = 1, .MipLevels = 1, .Format = FORMATS[i], .SampleDesc = {1, 0}, .Flags = is_output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
         device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &texture, is_output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&textures[i]));
      }
      inputs.source_color = textures[0].Get();
      inputs.depth_buffer = textures[1].Get();
      inputs.motion_vectors = textures[2].Get();
      inputs.output_color = textures[3].Get();
   }

   // The GPU stops before it until OpenGate
   void Execute()
   {
      list->Close();
      queue->Wait(gate.Get(), opened + 1);
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      Lifetime::MoveReferencesToQueue(queue.Get(), 1, lists);
   }

   // Without waiting for the GPU: on another allocator, the last one is in use
   void Reset()
   {
      used.push_back(allocator);
      device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.ReleaseAndGetAddressOf()));
      list->Reset(allocator.Get(), nullptr);
      Lifetime::ForgetReferences(list.Get());
   }

   void OpenGate()
   {
      ComPtr<ID3D12Fence> done;
      device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done));
      queue->Signal(done.Get(), 1);
      gate->Signal(++opened);
      done->SetEventOnCompletion(1, nullptr); // Waits
   }

   // The next execution of any list
   void Collect() { Lifetime::MoveReferencesToQueue(queue.Get(), 0, nullptr); }

   std::vector<ComPtr<ID3D12CommandAllocator>> used;
};

SR::SettingsData GetSettings(uint32_t quality = 0)
{
   return {.output_width = SIZE, .output_height = SIZE, .render_width = SIZE, .render_height = SIZE, .max_render_width = SIZE, .max_render_height = SIZE, .luma_taa_quality = quality};
}

// ---- DLSS ----

void TestRetired()
{
   namespace Dlss = SR::D3D12::Dlss;
   {
      ngx = {};
      Gpu gpu;
      Dlss::State state;
      Dlss::Init(state, gpu.device.Get());
      SR::SettingsData settings = GetSettings();
      const auto draw = [&] { return Dlss::UpdateSettings(state, gpu.list.Get(), settings) && Dlss::Evaluate(state, gpu.list.Get(), gpu.inputs, {.render_width = SIZE, .render_height = SIZE}); };
      Check(draw() && SR::NgxUsers::d3d12.count == 1, "DLSS: draws");
      gpu.Execute();
      gpu.Reset();
      settings.render_preset = 1;
      Check(draw() && ngx.features.size() == 2 && ngx.released == 0, "DLSS: a feature whose list the GPU hasn't run outlives the settings");
      Check(Dlss::ReleaseRetired(state) == 2 && ngx.released == 0, "DLSS: also a present");
      gpu.OpenGate();
      std::thread([&] { gpu.Collect(); }).join();
      Check(ngx.released == 0, "DLSS: the queue that lets go of it, on any thread, doesn't call NGX under its lock");
      Check(Dlss::ReleaseRetired(state) == 1 && ngx.released == 1 && ngx.features.size() == 1 && ngx.released_on == std::this_thread::get_id(), "DLSS: the next present does");
      Dlss::ReleaseRetired(state);
      Check(ngx.released == 1 && ngx.params.size() == 2, "DLSS: once, with its parameters");

      // Nothing holds the one that only a dropped list used
      Dlss::ReleaseResources(state);
      gpu.list->Close();
      gpu.Reset();
      Check(ngx.released == 1, "DLSS: nor does a list that is recorded again");
      settings.render_preset = 2;
      Check(draw() && ngx.released == 2 && ngx.features.size() == 1, "DLSS: it goes before the next one is made");
      gpu.list->Close();
      gpu.Reset();
      Dlss::Deinit(state);
      Check(ngx.released == 3 && ngx.shutdowns == 1 && ngx.params.empty() && SR::NgxUsers::d3d12.count == 0, "DLSS: NGX ends after the last feature");
      Check(ngx.faults == 0, "DLSS: every one goes once, while NGX runs");
   }

   {
      ngx = {};
      Gpu gpu;
      {
         Dlss::State state;
         Dlss::Init(state, gpu.device.Get());
         Dlss::UpdateSettings(state, gpu.list.Get(), GetSettings());
         Dlss::Evaluate(state, gpu.list.Get(), gpu.inputs, {.render_width = SIZE, .render_height = SIZE});
         gpu.Execute();
         Dlss::Deinit(state);
      }
      Check(ngx.released == 0 && ngx.shutdowns == 0 && SR::NgxUsers::d3d12.count == 1, "DLSS: NGX doesn't end under a feature the GPU still uses");
      gpu.OpenGate();
      gpu.Collect();
      gpu.Reset();
      Check(ngx.released == 0 && ngx.shutdowns == 0 && ngx.faults == 0, "DLSS: and what lets go of it after the provider is gone calls nothing");
      SR::NgxUsers::d3d12.count = 0;
   }
}

// ---- Luma TAA ----

std::shared_ptr<const Shaders::CompiledShader> Compile(std::string_view value)
{
   const std::string source = "RWTexture2D<float4> output : register(u1); [numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = " + std::string(value) + "; }";
   ComPtr<ID3DBlob> blob;
   D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, nullptr);
   auto compiled = std::make_shared<Shaders::CompiledShader>();
   const auto* const bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
   compiled->bytecode.assign(bytes, bytes + blob->GetBufferSize());
   return compiled;
}

// On a thread of its own, as the workers
void RunJob()
{
   std::function<void()> job = std::move(jobs.front());
   jobs.erase(jobs.begin());
   std::thread(job).join();
}

void TestPipelines()
{
   namespace Taa = SR::D3D12::LumaTaa;
   const auto good = Compile("1"), other = Compile("2");
   const auto refused = std::make_shared<Shaders::CompiledShader>();
   refused->bytecode.assign(64, uint8_t(0));
   shaders = {good, refused, other};
   jobs.clear();
   Gpu gpu;
   Taa::State state;
   const SR::DrawParams params = {.render_width = SIZE, .render_height = SIZE, .near_plane = 0.1f, .far_plane = 1000.f};
   bool settings_taken = true;
   const auto draw = [&](uint32_t quality) {
      state.refusal.reset();
      settings_taken &= Taa::UpdateSettings(state, gpu.list.Get(), GetSettings(quality));
      return Taa::Evaluate(state, gpu.list.Get(), gpu.inputs, params);
   };
   SR::SettingsData too_large = GetSettings();
   too_large.render_width = too_large.max_render_width = SIZE * 2;

   Taa::PreparePipeline(state, GetSettings());
   Check(jobs.empty(), "Luma TAA: nothing is made before it's initialized");
   Taa::Init(state, gpu.device.Get());
   Taa::PreparePipeline(state, too_large);
   Check(jobs.empty(), "Luma TAA: nor for settings that it doesn't take");
   Check(!draw(0) && !state.refusal && jobs.size() == 1, "Luma TAA: the first draw leaves the frame to the game and has a worker make the pipeline, the one it needs");
   Check(!draw(0) && !state.refusal && !state.history.valid && jobs.size() == 1, "Luma TAA: so do the next ones, without another job");
   RunJob();
   Check(draw(0) && !state.refusal && state.history.valid && jobs.empty(), "Luma TAA: it draws once that's done");

   // A quality whose shader the device refuses
   Check(!draw(1) && !state.refusal && jobs.size() == 1, "Luma TAA: another quality is waited for too");
   Check(draw(0) && !state.refusal && jobs.size() == 1, "Luma TAA: meanwhile the first one still draws");
   RunJob();
   Check(!draw(1) && state.refusal && state.refusal->reason.contains("refused its pipeline"), "Luma TAA: one that the device refused is a refusal");
   Check(draw(0) && !state.refusal && jobs.empty(), "Luma TAA: of that shader alone");

   // At the present
   Taa::PreparePipeline(state, GetSettings(2));
   Taa::PreparePipeline(state, GetSettings(2));
   Check(jobs.size() == 1, "Luma TAA: the present has it made, once");
   RunJob();
   Check(draw(2) && jobs.empty(), "Luma TAA: the first draw after it has it");

   // The shader is replaced, while a list has the old one's pipeline and a job makes another
   draw(0);
   const ComPtr<ID3D12PipelineState> old = state.pipelines.at(SR::LumaTaa::GetShaderHash(GetSettings()))->object;
   gpu.Execute();
   gpu.Reset();
   shaders[0] = refused;
   Check(!draw(0) && jobs.size() == 1, "Luma TAA: another shader's pipeline is made when it's replaced");
   shaders[0] = other;
   Check(!draw(0) && jobs.size() == 2, "Luma TAA: also while the last one's still is");
   old->AddRef();
   Check(old->Release() > 1, "Luma TAA: the list that the GPU hasn't run keeps the old one");
   RunJob();
   Check(!draw(0) && !state.refusal, "Luma TAA: what a job for an older shader made isn't taken for the new one's");
   RunJob();
   Check(draw(0), "Luma TAA: the new one draws");
   gpu.Execute();
   gpu.OpenGate();
   gpu.OpenGate();
   Check(settings_taken && gpu.device->GetDeviceRemovedReason() == S_OK, "Luma TAA: the GPU ran the draws");

   // The device goes while a job waits
   gpu.Reset();
   shaders[0] = Compile("3");
   Check(!draw(0) && jobs.size() == 1, "Luma TAA: a job waits");
   Taa::Deinit(state);
   RunJob();
   Check(state.pipelines.empty() && !state.device, "Luma TAA: after the end it makes its own, and leaves the state alone");
}
} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   TestRetired();
   TestPipelines();
   std::printf("%d failures\n", failures);
   return failures;
}
