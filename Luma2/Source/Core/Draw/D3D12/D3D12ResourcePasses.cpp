#include "Draw/D3D12/D3D12ResourcePasses.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <wrl/client.h>

#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/Trace.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Draw {
namespace D3D12 {
namespace {
struct RootKey
{
   uint32_t constants_register = 0;
   uint32_t constants = 0;
   uint32_t sources = 0;
   uint32_t outputs = 0;
   bool compute = false;

   friend bool operator==(const RootKey&, const RootKey&) = default;
};

struct RootEntry
{
   RootKey key;
   ComPtr<ID3D12RootSignature> object;
};

struct PipelineEntry
{
   ID3D12RootSignature* root_signature = nullptr;
   // Null vertex shader for a compute pipeline. Another object of a name is a reloaded shader.
   uint64_t vertex_name = 0;
   uint64_t name = 0;
   std::shared_ptr<const Shaders::CompiledShader> vertex_shader;
   std::shared_ptr<const Shaders::CompiledShader> shader;
   uint32_t target_count = 0;
   std::array<DXGI_FORMAT, MAX_PASS_TARGETS> formats = {}; // Of the targets
   D3D12_RENDER_TARGET_BLEND_DESC blend = {};
   ComPtr<ID3D12PipelineState> object; // Null when the device refused it: not tried again until the shader changes
};

struct DeviceState
{
   std::mutex mutex; // Never held with another of Luma's draw caches'
   std::vector<RootEntry> roots;
   std::vector<PipelineEntry> pipelines;
   ComPtr<ID3D12DescriptorHeap> rtv_heap; // MAX_PASS_TARGETS descriptors, read when the list binds them
};

std::shared_ptr<const Shaders::CompiledShader> GetCompiled(ID3D12Device* device, uint64_t name_hash)
{
   const std::optional<uint32_t> index = Resources::Database::Find(name_hash);
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device);
   std::shared_ptr<const Shaders::CompiledShader> compiled = index && store ? Resources::Database::GetShader(*store, *index).compiled : nullptr;
   return compiled && !compiled->bytecode.empty() ? compiled : nullptr;
}

bool Retain(ID3D12GraphicsCommandList* command_list, IUnknown* object)
{
   Hooks::Lifetime::D3D12::RetainedObject retained;
   Hooks::Lifetime::D3D12::Replace(retained, ComPtr<IUnknown>(object));
   return Hooks::Lifetime::D3D12::Reference(command_list, retained) != nullptr;
}

// Parameter 0 the constants, then the table of sources and outputs; one the pass doesn't use isn't there
ID3D12RootSignature* GetRoot(ID3D12Device* device, DeviceState& state, const RootKey& key)
{
   if (const auto found = std::ranges::find(state.roots, key, &RootEntry::key); found != state.roots.end())
      return found->object.Get();
   const HMODULE module = GetModuleHandleW(L"d3d12.dll");
   const auto serialize = module ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(module, "D3D12SerializeRootSignature")) : nullptr;
   if (!serialize)
      return nullptr;
   std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges = {};
   UINT range_count = 0;
   if (key.sources)
      ranges[range_count++] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, key.sources, 0, 0, 0};
   if (key.outputs)
      ranges[range_count++] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, key.outputs, 0, 0, key.sources};
   std::array<D3D12_ROOT_PARAMETER, 2> parameters = {};
   UINT parameter_count = 0;
   if (key.constants)
   {
      parameters[parameter_count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      parameters[parameter_count++].Constants = {key.constants_register, 0, key.constants};
   }
   if (range_count)
   {
      parameters[parameter_count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[parameter_count++].DescriptorTable = {range_count, ranges.data()};
   }
   std::array<D3D12_STATIC_SAMPLER_DESC, 2> samplers = {};
   for (UINT i = 0; i < samplers.size(); i++)
   {
      samplers[i].Filter = (i == 0) != key.compute ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
      samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      samplers[i].MaxAnisotropy = 1;
      samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
      samplers[i].ShaderRegister = i;
   }
   const D3D12_ROOT_SIGNATURE_DESC desc = {parameter_count, parameters.data(), UINT(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE};
   ComPtr<ID3DBlob> blob;
   ComPtr<ID3D12RootSignature> object;
   if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) ||
      FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&object))))
      return nullptr;
   return state.roots.emplace_back(key, std::move(object)).object.Get();
}

ComPtr<ID3D12PipelineState> CreatePipeline(ID3D12Device* device, const PipelineEntry& entry)
{
   ComPtr<ID3D12PipelineState> object;
   HRESULT result = E_FAIL;
   if (!entry.vertex_shader)
   {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = entry.root_signature;
      desc.CS = {entry.shader->bytecode.data(), entry.shader->bytecode.size()};
      result = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&object));
   }
   else
   {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = entry.root_signature;
      desc.VS = {entry.vertex_shader->bytecode.data(), entry.vertex_shader->bytecode.size()};
      desc.PS = {entry.shader->bytecode.data(), entry.shader->bytecode.size()};
      desc.BlendState.RenderTarget[0] = entry.blend; // Of all the targets: IndependentBlendEnable is off
      desc.SampleMask = UINT_MAX;
      desc.RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE, .DepthClipEnable = TRUE};
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.NumRenderTargets = entry.target_count;
      std::ranges::copy(entry.formats, desc.RTVFormats);
      desc.SampleDesc = {1, 0};
      result = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&object));
   }
   if (FAILED(result))
   {
      Log::Warning("Draw: the D3D12 pipeline of {} couldn't be made: {:#x}", Resources::Database::GetName(entry.name), uint32_t(result));
      return nullptr;
   }
   Resources::Database::D3D12::NamePipeline(object.Get(), entry.name);
   return object;
}

ComPtr<ID3D12PipelineState> GetPipeline(ID3D12Device* device, DeviceState& state, PipelineEntry&& wanted)
{
   const auto same_pass = [&](const PipelineEntry& entry) {
      return entry.root_signature == wanted.root_signature && entry.vertex_name == wanted.vertex_name && entry.name == wanted.name &&
         entry.target_count == wanted.target_count && entry.formats == wanted.formats && std::memcmp(&entry.blend, &wanted.blend, sizeof(entry.blend)) == 0;
   };
   auto found = std::ranges::find_if(state.pipelines, same_pass);
   if (found != state.pipelines.end() && found->shader == wanted.shader && found->vertex_shader == wanted.vertex_shader)
      return found->object;
   wanted.object = CreatePipeline(device, wanted);
   if (found == state.pipelines.end())
      found = state.pipelines.insert(found, std::move(wanted));
   else
      *found = std::move(wanted);
   return found->object;
}

DXGI_FORMAT GetFormat(const PassTexture& texture)
{
   return texture.format != DXGI_FORMAT_UNKNOWN || !texture.resource ? texture.format : texture.resource->GetDesc().Format;
}

void WriteSource(ID3D12Device* device, const PassTexture& texture, D3D12_CPU_DESCRIPTOR_HANDLE destination)
{
   D3D12_SHADER_RESOURCE_VIEW_DESC desc = {texture.resource ? GetFormat(texture) : DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
   desc.Texture2D = {texture.first_mip, texture.mips ? texture.mips : UINT_MAX, 0, 0.f};
   if (!texture.resource)
      desc.Texture2D = {0, 1, 0, 0.f};
   device->CreateShaderResourceView(texture.resource, &desc, destination);
}

void WriteOutput(ID3D12Device* device, const PassTexture& texture, D3D12_CPU_DESCRIPTOR_HANDLE destination)
{
   D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {texture.resource ? GetFormat(texture) : DXGI_FORMAT_R32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
   desc.Texture2D = {texture.first_mip, 0};
   device->CreateUnorderedAccessView(texture.resource, nullptr, &desc, destination);
}

struct Descriptors
{
   ComPtr<ID3D12DescriptorHeap> own_heap; // Null: in the tail of the game's bound heap
   D3D12_GPU_DESCRIPTOR_HANDLE table = {};
};

// They stay unchanged until the list has executed
std::optional<Descriptors> WriteDescriptors(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, std::span<const PassTexture> sources,
   std::span<const PassTexture> outputs)
{
   Descriptors descriptors;
   const UINT count = UINT(sources.size() + outputs.size());
   if (!count)
      return descriptors;
   D3D12_CPU_DESCRIPTOR_HANDLE cpu = {};
   ID3D12DescriptorHeap* const bound_heap = Resources::Database::D3D12::GetBoundHeap(command_list);
   if (const auto range = bound_heap ? Resources::HeapTail::D3D12::AllocateRing(command_list, bound_heap, count) : std::nullopt)
   {
      cpu = range->cpu;
      descriptors.table = range->gpu;
   }
   else
   {
      const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
      if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&descriptors.own_heap))) || !Retain(command_list, descriptors.own_heap.Get()))
         return std::nullopt;
      cpu = descriptors.own_heap->GetCPUDescriptorHandleForHeapStart();
      descriptors.table = descriptors.own_heap->GetGPUDescriptorHandleForHeapStart();
   }
   const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   for (const PassTexture& source : sources)
   {
      WriteSource(device, source, cpu);
      cpu.ptr += increment;
   }
   for (const PassTexture& output : outputs)
   {
      WriteOutput(device, output, cpu);
      cpu.ptr += increment;
   }
   return descriptors;
}

bool AreValid(const PassInputs& inputs, size_t outputs)
{
   return inputs.constants.size() <= MAX_PASS_CONSTANTS && inputs.sources.size() + outputs <= MAX_PASS_TEXTURES;
}

RootKey GetRootKey(const PassInputs& inputs, size_t outputs, bool compute)
{
   return {.constants_register = inputs.constants.empty() ? 0 : inputs.constants_register,
      .constants = uint32_t(inputs.constants.size()),
      .sources = uint32_t(inputs.sources.size()),
      .outputs = uint32_t(outputs),
      .compute = compute};
}

void RestoreAfterPass(ID3D12GraphicsCommandList* command_list)
{
   Resources::Database::D3D12::RestoreListState(command_list);
   Restore(command_list);
}
} // namespace

bool DrawResources(ID3D12GraphicsCommandList* command_list, const ResourcePass& pass)
{
   const auto is_bindable = [](const PassTarget& target) { return target.handle.ptr != 0 || target.texture.resource != nullptr; };
   if (!command_list || !is_bindable(pass.target) || pass.more_targets.size() >= MAX_PASS_TARGETS || !std::ranges::all_of(pass.more_targets, is_bindable) ||
      !AreValid(pass.inputs, 0) || !Settings::IsEnabled() || command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return false;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return false;
   std::shared_ptr<const Shaders::CompiledShader> vertex_shader = GetCompiled(device.Get(), pass.vertex_shader);
   std::shared_ptr<const Shaders::CompiledShader> pixel_shader = GetCompiled(device.Get(), pass.pixel_shader);
   DeviceState* const state = vertex_shader && pixel_shader ? Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get()) : nullptr;
   if (!state)
      return false;

   std::unique_lock lock(state->mutex);
   ID3D12RootSignature* const root_signature = GetRoot(device.Get(), *state, GetRootKey(pass.inputs, 0, false));
   if (!root_signature)
      return false;
   std::array<const PassTarget*, MAX_PASS_TARGETS> targets = {&pass.target};
   uint32_t target_count = 1;
   for (const PassTarget& target : pass.more_targets)
      targets[target_count++] = &target;
   std::array<DXGI_FORMAT, MAX_PASS_TARGETS> formats = {};
   for (uint32_t i = 0; i < target_count; i++)
      formats[i] = GetFormat(targets[i]->texture);
   const ComPtr<ID3D12PipelineState> pipeline = GetPipeline(device.Get(), *state,
      {.root_signature = root_signature,
         .vertex_name = pass.vertex_shader,
         .name = pass.pixel_shader,
         .vertex_shader = std::move(vertex_shader),
         .shader = std::move(pixel_shader),
         .target_count = target_count,
         .formats = formats,
         .blend = pass.blend});
   if (!pipeline || !Retain(command_list, root_signature) || !Retain(command_list, pipeline.Get()))
      return false;
   if (!state->rtv_heap)
   {
      const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, UINT(MAX_PASS_TARGETS), D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
      if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&state->rtv_heap))))
         return false;
   }
   const std::optional<Descriptors> descriptors = WriteDescriptors(command_list, device.Get(), pass.inputs.sources, {});
   if (!descriptors)
      return false;

   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, MAX_PASS_TARGETS> handles = {};
   const UINT rtv_increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   for (uint32_t i = 0; i < target_count; i++)
   {
      handles[i] = targets[i]->handle;
      if (handles[i].ptr)
         continue;
      const PassTexture& texture = targets[i]->texture;
      handles[i] = {state->rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * rtv_increment};
      D3D12_RENDER_TARGET_VIEW_DESC desc = {formats[i], D3D12_RTV_DIMENSION_TEXTURE2D};
      desc.Texture2D.MipSlice = texture.first_mip;
      device->CreateRenderTargetView(texture.resource, &desc, handles[i]);
   }
   command_list->OMSetRenderTargets(target_count, handles.data(), FALSE, nullptr);
   lock.unlock();

   if (descriptors->own_heap)
      command_list->SetDescriptorHeaps(1, descriptors->own_heap.GetAddressOf());
   command_list->SetGraphicsRootSignature(root_signature);
   command_list->SetPipelineState(pipeline.Get());
   UINT parameter = 0;
   if (!pass.inputs.constants.empty())
      command_list->SetGraphicsRoot32BitConstants(parameter++, UINT(pass.inputs.constants.size()), pass.inputs.constants.data(), 0);
   if (!pass.inputs.sources.empty())
      command_list->SetGraphicsRootDescriptorTable(parameter, descriptors->table);
   const D3D12_VIEWPORT viewport = {0.f, 0.f, float(pass.viewport_size.x), float(pass.viewport_size.y), 0.f, 1.f};
   const D3D12_RECT scissor = {0, 0, LONG(pass.viewport_size.x), LONG(pass.viewport_size.y)};
   command_list->RSSetViewports(1, &viewport);
   command_list->RSSetScissorRects(1, &scissor);
   command_list->IASetPrimitiveTopology(pass.vertex_count == 4 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   command_list->DrawInstanced(pass.vertex_count, 1, 0, 0);
   Trace::Capture::RecordLumaPass(command_list, pass.name);
   RestoreAfterPass(command_list);
   return true;
}

bool DispatchResources(ID3D12GraphicsCommandList* command_list, const ResourceDispatch& pass)
{
   if (!command_list || pass.outputs.empty() || !AreValid(pass.inputs, pass.outputs.size()) || !Settings::IsEnabled() ||
      (command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && command_list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE))
      return false;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return false;
   std::shared_ptr<const Shaders::CompiledShader> shader = GetCompiled(device.Get(), pass.shader);
   DeviceState* const state = shader ? Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get()) : nullptr;
   if (!state)
      return false;

   ID3D12RootSignature* root_signature = nullptr;
   ComPtr<ID3D12PipelineState> pipeline;
   {
      std::scoped_lock lock(state->mutex);
      root_signature = GetRoot(device.Get(), *state, GetRootKey(pass.inputs, pass.outputs.size(), true));
      if (!root_signature)
         return false;
      pipeline = GetPipeline(device.Get(), *state, {.root_signature = root_signature, .name = pass.shader, .shader = std::move(shader)});
   }
   if (!pipeline || !Retain(command_list, root_signature) || !Retain(command_list, pipeline.Get()))
      return false;
   const std::optional<Descriptors> descriptors = WriteDescriptors(command_list, device.Get(), pass.inputs.sources, pass.outputs);
   if (!descriptors)
      return false;

   if (descriptors->own_heap)
      command_list->SetDescriptorHeaps(1, descriptors->own_heap.GetAddressOf());
   command_list->SetComputeRootSignature(root_signature);
   command_list->SetPipelineState(pipeline.Get());
   UINT parameter = 0;
   if (!pass.inputs.constants.empty())
      command_list->SetComputeRoot32BitConstants(parameter++, UINT(pass.inputs.constants.size()), pass.inputs.constants.data(), 0);
   command_list->SetComputeRootDescriptorTable(parameter, descriptors->table);
   command_list->Dispatch(pass.groups.x, pass.groups.y, 1);
   Trace::Capture::RecordLumaPass(command_list, pass.name, ShaderStage::Compute);
   RestoreAfterPass(command_list);
   return true;
}

void ReleaseResourcePassObjects(ID3D12Device* device)
{
   Hooks::Lifetime::RemoveState<DeviceState>(device);
}
} // namespace D3D12
} // namespace Draw
} // namespace Luma
