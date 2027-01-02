#include "Effects/SuperResolution/D3D12/D3D12LumaTaa.hpp"

#include <atomic>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>

#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "System/JobQueue.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma::Effects::SR::D3D12::LumaTaa {
namespace {
using Hooks::Lifetime::D3D12::Retain;
using Microsoft::WRL::ComPtr;
using namespace SR::LumaTaa;
namespace DB = ::Luma::Resources::Database;
namespace Format = Utils::Format::DXGI;
constexpr auto READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto WRITE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

bool CreateRootSignature(ID3D12Device* device, ComPtr<ID3D12RootSignature>& root_signature)
{
   const HMODULE module = GetModuleHandleW(L"d3d12.dll");
   const auto serialize = module ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(module, "D3D12SerializeRootSignature")) : nullptr;
   const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SRV_COUNT, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UAV_COUNT, 0, 0, SRV_COUNT}};
   D3D12_ROOT_PARAMETER parameters[2] = {};
   parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
   parameters[0].Constants = {0, 0, sizeof(Constants) / sizeof(uint32_t)};
   parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   parameters[1].DescriptorTable = {UINT(std::size(ranges)), ranges};
   D3D12_STATIC_SAMPLER_DESC sampler = {};
   sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
   sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   sampler.MaxAnisotropy = 1;
   sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
   sampler.MaxLOD = D3D12_FLOAT32_MAX;
   const D3D12_ROOT_SIGNATURE_DESC desc = {UINT(std::size(parameters)), parameters, 1, &sampler};
   ComPtr<ID3DBlob> blob;
   return serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) &&
      SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_signature)));
}

// Committed resources start zeroed, which is an empty history, lock and sample
bool CreateTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format, ComPtr<ID3D12Resource>& texture)
{
   const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, READ, nullptr, IID_PPV_ARGS(&texture)));
}

bool CreateResources(ID3D12Device* device, const SettingsData& settings, Resources& resources)
{
   const UINT width = settings.output_width, height = settings.output_height;
   const UINT history_scale = HasHistory2x(settings) ? 2 : 1;
   for (ComPtr<ID3D12Resource>& texture : resources.history)
      if (!CreateTexture(device, width * history_scale, height * history_scale, DXGI_FORMAT_R16G16B16A16_FLOAT, texture))
         return false;
   for (ComPtr<ID3D12Resource>& texture : resources.locks)
      if (!CreateTexture(device, width, height, settings.luma_taa_quality >= MEDIUM_QUALITY ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, texture))
         return false;
   if (HasRepeatCheck(settings))
      for (ComPtr<ID3D12Resource>& texture : resources.samples)
         if (!CreateTexture(device, width, height, DXGI_FORMAT_R16_UINT, texture))
            return false;
   if (HasResurrection(settings))
   {
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(width) * height * RESURRECTION_STRIDE, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resources.resurrection))))
         return false;
   }
   return true;
}

// Null while the shader compiles. The first call for a shader starts the job that makes its pipeline.
std::shared_ptr<const Pipeline> GetPipeline(State& state, uint64_t hash)
{
   const auto store = Shaders::GetStore(state.device.Get());
   const std::optional<uint32_t> index = DB::Find(hash);
   const auto shader = store && index ? DB::GetShader(*store, *index).compiled : nullptr;
   if (!shader || shader->bytecode.empty())
      return nullptr;
   std::shared_ptr<Pipeline>& pipeline = state.pipelines[hash];
   if (!pipeline || pipeline->shader != shader)
   {
      pipeline = std::make_shared<Pipeline>(shader);
      System::Jobs::Queue(
         "Creating pipelines",
         [made = pipeline, device = state.device, root_signature = state.root_signature, hash] {
            Hooks::Scope::Guard scope;
            const D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {.pRootSignature = root_signature.Get(), .CS = {made->shader->bytecode.data(), made->shader->bytecode.size()}};
            if (const HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&made->object)); FAILED(hr))
               Log::Error("SR: the device refused Luma TAA's pipeline (hr=0x{:08X})", uint32_t(hr));
            else
               DB::D3D12::NamePipeline(made->object.Get(), hash);
            made->finished.store(true, std::memory_order_release);
         },
         [] { return System::Jobs::Outcome(); });
   }
   return pipeline;
}

// Unordered access has no sRGB views
DXGI_FORMAT GetUavFormat(DXGI_FORMAT format)
{
   if (Format::GetEncoding(format) == Format::Encoding::UnormSrgb)
      return Format::GetTyped(Format::GetTypeless(format), Format::Encoding::Unorm);
   return Format::GetDefaultTyped(format);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
   return barrier;
}

D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* resource)
{
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
   barrier.UAV.pResource = resource;
   return barrier;
}
} // namespace

bool Init(State& state, ID3D12Device* device)
{
   Deinit(state);
   state.capabilities.initialized = true;
   if (!device || !GetOptions().luma_taa)
      return false;
   Hooks::Scope::Guard scope;
   if (!CreateRootSignature(device, state.root_signature))
   {
      Log::Error("SR: failed to create Luma TAA's root signature");
      return false;
   }
   state.device = device;
   state.capabilities.supported = true;
   return true;
}

void Deinit(State& state)
{
   // The lists that used the objects still hold them
   state = {};
}

void PreparePipeline(State& state, const SettingsData& settings)
{
   if (state.capabilities.supported && Supports(settings))
      GetPipeline(state, GetShaderHash(settings));
}

void ReleaseResources(State& state)
{
   state.resources = {};
   state.history.valid = false;
   state.settings = {};
}

bool UpdateSettings(State& state, ID3D12GraphicsCommandList* command_list, const SettingsData& settings)
{
   if (!command_list || !state.capabilities.supported)
      return false;
   if (!Supports(settings))
   {
      state.refusal = {"the render resolution is above the output's"};
      return false;
   }
   if (state.resources.history[0] && SharesResources(state.settings, settings))
   {
      state.settings = settings;
      return true;
   }
   // Each quality level has its own resources, and another level's locks mean nothing here: start over
   ReleaseResources(state);
   Hooks::Scope::Guard scope;
   if (!CreateResources(state.device.Get(), settings, state.resources))
   {
      ReleaseResources(state);
      state.refusal = {"the device has no memory for its textures", true};
      return false;
   }
   state.settings = settings;
   return true;
}

bool Evaluate(State& state, ID3D12GraphicsCommandList* command_list, const DrawInputs<ID3D12Resource>& inputs, const DrawParams& params)
{
   const SettingsData& settings = state.settings;
   if (!command_list || !state.resources.history[0] || !HasRequiredInputs(inputs))
      return false;
   if (!Supports(settings, params))
   {
      state.refusal = {"the draw's render resolution isn't one that the game announced", true}; // It may announce it a frame later
      return false;
   }
   Hooks::Scope::Guard scope;
   const std::shared_ptr<const Pipeline> made = GetPipeline(state, GetShaderHash(settings));
   const bool is_finished = made && made->finished.load(std::memory_order_acquire);
   ID3D12PipelineState* const pipeline = is_finished ? made->object.Get() : nullptr;
   if (!pipeline)
   {
      // Not ready yet, which is no refusal: the game's own draw runs meanwhile
      if (is_finished)
      {
         state.refusal = {"the device refused its pipeline (see Luma.log)"};
      }
      state.history.valid = false;
      return false;
   }

   const Resources& resources = state.resources;
   const uint32_t write = state.history.GetWriteIndex();
   const auto sample = [&](uint32_t draws_ago) { return resources.samples[state.history.GetSampleIndex(draws_ago)].Get(); };
   ID3D12Resource* const history = resources.history[write].Get();
   ID3D12Resource* const lock = resources.locks[write].Get();
   ID3D12Resource* const output_sample = sample(0);
   ID3D12Resource* const resurrection = resources.resurrection.Get();
   ID3D12Resource* const srvs[SRV_COUNT] = {inputs.source_color, inputs.depth_buffer, inputs.motion_vectors, resources.history[write ^ 1].Get(),
      sample(JITTER_PHASES), resources.locks[write ^ 1].Get(), sample(1), inputs.bias_mask};
   ID3D12Resource* const uavs[UAV_COUNT] = {history, inputs.output_color, resurrection, lock, output_sample};

   // Descriptors can't change until the list executes: a heap per draw
   const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, SRV_COUNT + UAV_COUNT, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
   ComPtr<ID3D12DescriptorHeap> heap;
   if (FAILED(state.device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))))
   {
      state.refusal = {"the device made no descriptor heap", true};
      return false;
   }
   IUnknown* const objects[] = {heap.Get(), state.root_signature.Get(), pipeline, srvs[3], srvs[4], srvs[5], srvs[6], history, lock, output_sample, resurrection};
   for (IUnknown* const object : objects)
      if (object && !Retain(command_list, object))
         return false;

   // Null views fill the registers without a texture
   const UINT increment = state.device->GetDescriptorHandleIncrementSize(heap_desc.Type);
   D3D12_CPU_DESCRIPTOR_HANDLE descriptor = heap->GetCPUDescriptorHandleForHeapStart();
   for (ID3D12Resource* const resource : srvs)
   {
      D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
      desc.Format = resource ? Format::GetDefaultTyped(resource->GetDesc().Format) : DXGI_FORMAT_R8_UNORM;
      desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      desc.Texture2D.MipLevels = 1;
      state.device->CreateShaderResourceView(resource, &desc, descriptor);
      descriptor.ptr += increment;
   }
   for (uint32_t i = 0; i < UAV_COUNT; i++)
   {
      D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
      if (i == RESURRECTION_UAV && resurrection)
      {
         desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
         desc.Buffer.NumElements = settings.output_width * settings.output_height;
         desc.Buffer.StructureByteStride = RESURRECTION_STRIDE;
      }
      else
      {
         desc.Format = uavs[i] ? GetUavFormat(uavs[i]->GetDesc().Format) : DXGI_FORMAT_R8_UNORM;
         desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      }
      state.device->CreateUnorderedAccessView(uavs[i], nullptr, &desc, descriptor);
      descriptor.ptr += increment;
   }

   std::array<D3D12_RESOURCE_BARRIER, 4> barriers;
   UINT barrier_count = 0;
   for (ID3D12Resource* const resource : {history, lock, output_sample})
      if (resource)
         barriers[barrier_count++] = Transition(resource, READ, WRITE);
   // The previous draw's writes, which no transition orders before this one's reads
   if (resurrection)
      barriers[barrier_count++] = UavBarrier(resurrection);
   command_list->ResourceBarrier(barrier_count, barriers.data());

   const Constants constants = BeginDraw(state.history, settings, params, inputs.bias_mask != nullptr);
   command_list->SetDescriptorHeaps(1, heap.GetAddressOf());
   command_list->SetComputeRootSignature(state.root_signature.Get());
   command_list->SetComputeRoot32BitConstants(0, sizeof(constants) / sizeof(uint32_t), &constants, 0);
   command_list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
   command_list->SetPipelineState(pipeline);
   command_list->Dispatch((settings.output_width + 7) / 8, (settings.output_height + 7) / 8, 1);

   barrier_count = 0;
   for (ID3D12Resource* const resource : {history, lock, output_sample})
      if (resource)
         barriers[barrier_count++] = Transition(resource, WRITE, READ);
   barriers[barrier_count++] = UavBarrier(inputs.output_color);
   command_list->ResourceBarrier(barrier_count, barriers.data());
   SR::LumaTaa::FinishDraw(state.history);
   return true;
}

int GetJitterPhases(const State& state)
{
   return ComputeJitterPhases(state.settings);
}
} // namespace Luma::Effects::SR::D3D12::LumaTaa
