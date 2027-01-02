// The LOD bias of the game's heap samplers on D3D12 (Resources::Mirrors::D3D12::TrackSampler with Samplers::Options::bias_only), by the mip a shader
// reads with them. On WARP. Core's services are the stubs below. "Run.cmd" builds and runs it. The exit code is the failure count.
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12MirrorsInternal.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Trace/StateNames.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;
namespace Mirrors = Resources::Mirrors::D3D12;
namespace Samplers = Resources::Samplers;

namespace {
Samplers::Options options = {.upgrade = true, .bias_only = true};
float offset = 0.f;
uint32_t generation = 0;
bool swapping = true;
int failures = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   std::printf("%s failed (0x%08lX)\n", what, result);
   std::exit(1);
}
} // namespace

// ---- Core's services ----

namespace Luma {
void Log::Write(Level, std::string_view message) { std::printf("  log: %.*s\n", int(message.size()), message.data()); }

void Notifications::Assert(std::string_view, std::string_view, const char*, int) { Check(false, "an assertion of Core's"); }

Hooks::Scope::Guard::Guard() {}

Hooks::Scope::Guard::~Guard() {}

const Samplers::Options& Samplers::GetOptions() { return options; }

float Samplers::GetLodBiasOffset(Device) { return offset; }

uint32_t Samplers::GetGeneration(Device) { return generation; }

bool Samplers::IsSwapping() { return swapping; }

std::string Trace::StateNames::GetFilterName(uint32_t value) { return std::to_string(value); }

std::string Trace::StateNames::GetAddressName(uint32_t value) { return std::to_string(value); }

namespace Resources {
DXGI_FORMAT Upgrade::GetBestViewFormat(DXGI_FORMAT format, ViewKind, DXGI_FORMAT, DXGI_FORMAT) { return format; }

bool Chains::IsNeeded() { return false; }

bool Scaling::IsNeeded() { return false; }

bool Mirrors::HasAnyMirrors() { return false; }

bool Mirrors::HasAnyInPlace() { return false; }

void Mirrors::CountView(int) {}

ID3D12Resource* Mirrors::FindMirror(ID3D12Resource*) { return nullptr; }

ID3D12Resource* Mirrors::FindOriginal(ID3D12Resource*) { return nullptr; }

std::optional<Descriptors::D3D12::Descriptor> Descriptors::D3D12::Read(D3D12_CPU_DESCRIPTOR_HANDLE) { return std::nullopt; }
} // namespace Resources
} // namespace Luma

namespace {
constexpr UINT SAMPLERS = 4;
constexpr UINT MIPS = 4; // Each holds its index
constexpr UINT SIZE = 8;
constexpr float READ_MIP = 2.f; // What the gradients ask for
constexpr std::string_view SHADER = R"(
Texture2D<float> mips : register(t0);
SamplerState samplers[4] : register(s2, space98);
RWStructuredBuffer<float> result : register(u0);
[numthreads(1, 1, 1)] void main()
{
   [unroll] for (uint i = 0; i < 4; i++)
      result[i] = mips.SampleGrad(samplers[i], 0.5, float2(0.5, 0.0), float2(0.0, 0.5));
})";

struct Test
{
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> fence;
   UINT64 fence_value = 0;
   ComPtr<ID3D12RootSignature> root;
   ComPtr<ID3D12PipelineState> pipeline;
   ComPtr<ID3D12Resource> texture, result, readback;
   ComPtr<ID3D12DescriptorHeap> views, game_samplers, bound_samplers;
   UINT increment = 0;

   void Submit()
   {
      CheckResult(list->Close(), "Close");
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      CheckResult(queue->Signal(fence.Get(), ++fence_value), "Signal");
      CheckResult(fence->SetEventOnCompletion(fence_value, nullptr), "SetEventOnCompletion");
      CheckResult(allocator->Reset(), "Reset");
      CheckResult(list->Reset(allocator.Get(), nullptr), "Reset");
   }

   D3D12_CPU_DESCRIPTOR_HANDLE At(ID3D12DescriptorHeap* heap, UINT index) const { return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * increment}; }

   // As the hooks: the game's call, then Luma's
   void Create(ID3D12DescriptorHeap* heap, UINT index, const D3D12_SAMPLER_DESC& desc)
   {
      device->CreateSampler(&desc, At(heap, index));
      Mirrors::TrackSampler(device.Get(), At(heap, index), desc, true);
   }

   // `is_late`: a present on another thread comes between the game's call and Luma's
   void CopyToBound(bool is_late = false)
   {
      const auto from = At(game_samplers.Get(), 0), to = At(bound_samplers.Get(), 0);
      device->CopyDescriptorsSimple(SAMPLERS, to, from, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
      if (is_late)
         Mirrors::RefreshBoundSamplers();
      Mirrors::TrackCopiedDescriptors(device.Get(), to, from, SAMPLERS, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, true, swapping);
   }

   std::array<float, SAMPLERS> Read()
   {
      ID3D12DescriptorHeap* const heaps[] = {views.Get(), bound_samplers.Get()};
      list->SetDescriptorHeaps(2, heaps);
      list->SetComputeRootSignature(root.Get());
      list->SetPipelineState(pipeline.Get());
      list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootDescriptorTable(1, bound_samplers->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootUnorderedAccessView(2, result->GetGPUVirtualAddress());
      list->Dispatch(1, 1, 1);
      D3D12_RESOURCE_BARRIER barrier = {.Transition = {result.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE}};
      list->ResourceBarrier(1, &barrier);
      list->CopyResource(readback.Get(), result.Get());
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(1, &barrier);
      Submit();
      std::array<float, SAMPLERS> values = {};
      void* mapped = nullptr;
      CheckResult(readback->Map(0, nullptr, &mapped), "Map");
      memcpy(values.data(), mapped, sizeof(values));
      readback->Unmap(0, nullptr);
      std::printf("       mips %.3f %.3f %.3f %.3f\n", values[0], values[1], values[2], values[3]);
      return values;
   }

   ComPtr<ID3D12Resource> CreateResource(D3D12_HEAP_TYPE heap_type, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state)
   {
      const D3D12_HEAP_PROPERTIES heap = {heap_type};
      ComPtr<ID3D12Resource> resource;
      CheckResult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)), "CreateCommittedResource");
      return resource;
   }

   ComPtr<ID3D12DescriptorHeap> CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible)
   {
      const D3D12_DESCRIPTOR_HEAP_DESC desc = {type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
      ComPtr<ID3D12DescriptorHeap> heap;
      CheckResult(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
      if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
         Mirrors::TrackHeap(device.Get(), heap.Get(), desc);
      return heap;
   }

   void Setup()
   {
      ComPtr<IDXGIFactory4> factory;
      CheckResult(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
      ComPtr<IDXGIAdapter> warp;
      CheckResult(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
      CheckResult(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
      const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
      CheckResult(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
      CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
      CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
      CheckResult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
      increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

      const D3D12_DESCRIPTOR_RANGE srv = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
      const D3D12_DESCRIPTOR_RANGE samplers = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, SAMPLERS, 2, 98, 0};
      std::array<D3D12_ROOT_PARAMETER, 3> parameters = {};
      parameters[0].DescriptorTable = {1, &srv};
      parameters[1].DescriptorTable = {1, &samplers};
      parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
      const D3D12_ROOT_SIGNATURE_DESC root_desc = {UINT(parameters.size()), parameters.data()};
      ComPtr<ID3DBlob> blob, errors;
      CheckResult(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "D3D12SerializeRootSignature");
      CheckResult(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "CreateRootSignature");
      ComPtr<ID3DBlob> code;
      CheckResult(D3DCompile(SHADER.data(), SHADER.size(), nullptr, nullptr, nullptr, "main", "cs_5_1", 0, 0, &code, &errors), "D3DCompile");
      const D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc = {.pRootSignature = root.Get(), .CS = {code->GetBufferPointer(), code->GetBufferSize()}};
      CheckResult(device->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline)), "CreateComputePipelineState");

      constexpr UINT BYTES = SAMPLERS * sizeof(float);
      texture = CreateResource(D3D12_HEAP_TYPE_DEFAULT, {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, SIZE, SIZE, 1, MIPS, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET}, D3D12_RESOURCE_STATE_RENDER_TARGET);
      result = CreateResource(D3D12_HEAP_TYPE_DEFAULT, {D3D12_RESOURCE_DIMENSION_BUFFER, 0, BYTES, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      readback = CreateResource(D3D12_HEAP_TYPE_READBACK, {D3D12_RESOURCE_DIMENSION_BUFFER, 0, BYTES, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}, D3D12_RESOURCE_STATE_COPY_DEST);
      views = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
      device->CreateShaderResourceView(texture.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
      const auto targets = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
      for (UINT mip = 0; mip < MIPS; mip++)
      {
         const D3D12_RENDER_TARGET_VIEW_DESC view = {.Format = DXGI_FORMAT_R32_FLOAT, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D, .Texture2D = {mip}};
         device->CreateRenderTargetView(texture.Get(), &view, targets->GetCPUDescriptorHandleForHeapStart());
         const float color[4] = {float(mip)};
         list->ClearRenderTargetView(targets->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
      }
      const D3D12_RESOURCE_BARRIER barrier = {.Transition = {texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE}};
      list->ResourceBarrier(1, &barrier);
      Submit();
      game_samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SAMPLERS, false);
      bound_samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SAMPLERS, true);
   }
};

void SetOffset(float value)
{
   offset = value;
   generation++;
}

bool Near(float value, float expected)
{
   return std::abs(value - expected) < 0.05f;
}

void Run()
{
   Test test;
   test.Setup();
   constexpr D3D12_TEXTURE_ADDRESS_MODE WRAP = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
   const D3D12_SAMPLER_DESC anisotropic = {D3D12_FILTER_ANISOTROPIC, WRAP, WRAP, WRAP, 0.f, 4, D3D12_COMPARISON_FUNC_NEVER, {}, 0.f, D3D12_FLOAT32_MAX};
   D3D12_SAMPLER_DESC trilinear = anisotropic, own_bias = anisotropic;
   trilinear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
   own_bias.MipLODBias = 0.5f;

   std::printf("Descs\n");
   const auto mirror = Samplers::GetMirrorDesc(anisotropic, -0.5f);
   Check(!Samplers::GetMirrorDesc(anisotropic, 0.f), "no mirror at offset 0");
   Check(mirror && mirror->MaxAnisotropy == 4 && mirror->MipLODBias == -0.5f, "the game's anisotropy stays");

   std::printf("Made at offset 0\n");
   test.Create(test.game_samplers.Get(), 0, anisotropic);
   test.Create(test.game_samplers.Get(), 1, trilinear);
   test.Create(test.game_samplers.Get(), 2, own_bias);
   test.Create(test.game_samplers.Get(), 3, anisotropic);
   test.CopyToBound();
   std::array<float, SAMPLERS> mips = test.Read();
   Check(Near(mips[0], READ_MIP) && Near(mips[1], READ_MIP) && Near(mips[2], READ_MIP + 0.5f) && Near(mips[3], READ_MIP), "the game's mips");

   std::printf("Then -1, -0.5 and 0, each at the game's next copy\n");
   for (const float bias : {-1.f, -0.5f, 0.f})
   {
      SetOffset(bias);
      test.CopyToBound();
      mips = test.Read();
      Check(Near(mips[0], READ_MIP + bias) && Near(mips[3], READ_MIP + bias), "anisotropic ones get it");
      Check(Near(mips[1], READ_MIP) && Near(mips[2], READ_MIP + 0.5f), "trilinear and biased ones don't");
   }

   std::printf("Overwritten, and made in the shader-visible heap\n");
   SetOffset(-1.f);
   test.Create(test.game_samplers.Get(), 0, trilinear);
   test.CopyToBound();
   Check(Near(test.Read()[0], READ_MIP), "a trilinear one in its place has no bias");
   test.Create(test.game_samplers.Get(), 0, anisotropic);
   test.CopyToBound();
   Check(Near(test.Read()[0], READ_MIP - 1.f), "one made while there is an offset has it");
   test.Create(test.bound_samplers.Get(), 1, anisotropic);
   Check(Near(test.Read()[1], READ_MIP - 1.f), "one made there has it");
   SetOffset(0.f);
   test.Create(test.bound_samplers.Get(), 1, anisotropic);
   Check(Near(test.Read()[1], READ_MIP), "and not at offset 0");

   std::printf("Without another copy, at the next present\n");
   test.CopyToBound();
   for (const float bias : {-1.f, -0.5f, 0.f, -1.f})
   {
      SetOffset(bias);
      Mirrors::RefreshBoundSamplers();
      mips = test.Read();
      Check(Near(mips[0], READ_MIP + bias) && Near(mips[3], READ_MIP + bias), "anisotropic ones get it");
      Check(Near(mips[1], READ_MIP) && Near(mips[2], READ_MIP + 0.5f), "trilinear and biased ones don't");
   }
   swapping = false;
   Mirrors::RefreshBoundSamplers();
   Check(Near(test.Read()[0], READ_MIP), "Luma off: the game's");
   swapping = true;
   Mirrors::RefreshBoundSamplers();
   Check(Near(test.Read()[0], READ_MIP - 1.f), "on again: the bias is back");
   test.Create(test.bound_samplers.Get(), 1, anisotropic);
   SetOffset(-0.5f);
   Mirrors::RefreshBoundSamplers();
   Check(Near(test.Read()[1], READ_MIP - 0.5f), "one made in the shader-visible heap follows");
   test.Create(test.bound_samplers.Get(), 1, trilinear);
   test.Create(test.game_samplers.Get(), 0, trilinear);
   SetOffset(-1.f);
   test.CopyToBound(true);
   mips = test.Read();
   Check(Near(mips[0], READ_MIP) && Near(mips[3], READ_MIP - 1.f), "a trilinear one copied during a present stays");
   SetOffset(-0.5f);
   Mirrors::RefreshBoundSamplers();
   mips = test.Read();
   Check(Near(mips[0], READ_MIP) && Near(mips[1], READ_MIP) && Near(mips[3], READ_MIP - 0.5f), "and after the next change");
   test.device->CreateSampler(&trilinear, test.At(test.bound_samplers.Get(), 3));
   SetOffset(-1.f);
   Mirrors::RefreshBoundSamplers();
   Mirrors::TrackSampler(test.device.Get(), test.At(test.bound_samplers.Get(), 3), trilinear, true);
   Check(Near(test.Read()[3], READ_MIP), "one made there during a present stays too");
   test.bound_samplers.Reset();
   const uint32_t written = Mirrors::Internal::swapped_copies.Get();
   SetOffset(-0.5f);
   Mirrors::RefreshBoundSamplers();
   Check(Mirrors::Internal::swapped_copies.Get() == written, "nothing is written once the heap is gone");

   std::printf("Upgraded to 16x: made when its mirror is the same\n");
   options.bias_only = false;
   SetOffset(0.f);
   test.bound_samplers = test.CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SAMPLERS, true);
   D3D12_SAMPLER_DESC full = anisotropic;
   full.MaxAnisotropy = 16;
   Check(!Samplers::GetMirrorDesc(full, 0.f), "no mirror at offset 0");
   test.Create(test.game_samplers.Get(), 0, full);
   SetOffset(-1.f);
   test.CopyToBound();
   Check(Near(test.Read()[0], READ_MIP - 1.f), "a later offset reaches it");
   test.Create(test.game_samplers.Get(), 1, full);
   test.CopyToBound();
   Check(Near(test.Read()[1], READ_MIP - 1.f), "one made while there is an offset has it");
}
} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   Run();
   std::printf(failures ? "%d failed\n" : "All passed\n", failures);
   return failures;
}
