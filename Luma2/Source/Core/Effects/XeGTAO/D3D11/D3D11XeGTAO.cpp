#include "Effects/XeGTAO/D3D11/D3D11XeGTAO.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Hash.hpp"
#include <mutex>

namespace Luma::Effects::XeGTAO::D3D11 {
namespace {
using Microsoft::WRL::ComPtr;

struct Scratch
{
   UINT width = 0, height = 0;
   ComPtr<ID3D11ShaderResourceView> depth;
   ComPtr<ID3D11UnorderedAccessView> mips[5];
};

struct DeviceState
{
   std::mutex mutex;
   ComPtr<ID3D11Buffer> constants;
   ComPtr<ID3D11ShaderResourceView> lut;
   ComPtr<ID3D11SamplerState> point, linear;
   Scratch scratch;
};

DeviceState* Create(ID3D11Device* device)
{
   auto state = std::make_unique<DeviceState>();
   D3D11_BUFFER_DESC buffer = {sizeof(TemporalPassConstants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
   if (FAILED(device->CreateBuffer(&buffer, nullptr, &state->constants))) return nullptr;
   auto data = HilbertLut();
   D3D11_SUBRESOURCE_DATA init = {data.data(), 128};
   D3D11_TEXTURE2D_DESC desc = {64, 64, 1, 1, DXGI_FORMAT_R16_UINT, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE};
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(device->CreateTexture2D(&desc, &init, &texture)) || FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &state->lut))) return nullptr;
   D3D11_SAMPLER_DESC sampler = {};
   sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   sampler.MaxAnisotropy = 1;
   sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
   sampler.MaxLOD = D3D11_FLOAT32_MAX;
   sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   if (FAILED(device->CreateSamplerState(&sampler, &state->point))) return nullptr;
   sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
   if (FAILED(device->CreateSamplerState(&sampler, &state->linear))) return nullptr;
   return state.release();
}

bool Resize(ID3D11Device* device, Scratch& scratch, const Params& p)
{
   if (scratch.width == p.width && scratch.height == p.height) return true;
   Scratch next{p.width, p.height};
   D3D11_TEXTURE2D_DESC desc = {p.width, p.height, 5, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &next.depth))) return false;
   for (UINT i = 0; i < 5; ++i)
   {
      D3D11_UNORDERED_ACCESS_VIEW_DESC view = {desc.Format, D3D11_UAV_DIMENSION_TEXTURE2D};
      view.Texture2D.MipSlice = i;
      if (FAILED(device->CreateUnorderedAccessView(texture.Get(), &view, &next.mips[i]))) return false;
   }
   scratch = std::move(next);
   return true;
}

bool Matches(ID3D11View* view, const Params& p, ID3D11Resource* target = nullptr)
{
   ComPtr<ID3D11Resource> resource;
   view->GetResource(&resource);
   ComPtr<ID3D11Texture2D> texture;
   if (resource.Get() == target || FAILED(resource.As(&texture))) return false;
   D3D11_TEXTURE2D_DESC desc;
   texture->GetDesc(&desc);
   return desc.Width == p.width && desc.Height == p.height && desc.ArraySize == 1 && desc.SampleDesc.Count == 1;
}
} // namespace

void ReleaseDeviceObjects(ID3D11Device* device)
{
   if (IsEnabled()) Hooks::Lifetime::RemoveState<DeviceState>(device);
}

bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* depth, ID3D11UnorderedAccessView* output, const Params& p, ID3D11ShaderResourceView* normals, const Temporal* temporal,
   ID3D11ShaderResourceView* motion_vectors)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !context || !depth || !output || !Valid(p) || (temporal && !Valid(*temporal)) || !Matches(output, p)) return false;
   D3D11_UNORDERED_ACCESS_VIEW_DESC view;
   output->GetDesc(&view);
   if (view.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice) return false;
   ComPtr<ID3D11Resource> target;
   output->GetResource(&target);
   for (auto* input : {depth, normals, motion_vectors})
   {
      if (!input) continue;
      D3D11_SHADER_RESOURCE_VIEW_DESC srv;
      input->GetDesc(&srv);
      if (srv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || srv.Texture2D.MostDetailedMip || !Matches(input, p, target.Get())) return false;
   }
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   namespace DB = Resources::Database;
   auto* state = Hooks::Lifetime::GetOrCreateState<DeviceState>(device.Get(), [&] { return Create(device.Get()); });
   if (!state) return false;
   std::scoped_lock lock(state->mutex);
   auto hashes = ShadersFor(p, normals != nullptr);
   ComPtr<ID3D11ComputeShader> shaders[Count];
   for (unsigned i = 0; i < Count; ++i)
   {
      if (!hashes[i]) continue;
      auto* live = DB::D3D11::GetShader(device.Get(), hashes[i]);
      if (!live || !live->object || FAILED(live->object.As(&shaders[i]))) return false;
   }
   ComPtr<ID3D11ComputeShader> temporal_shader;
   if (temporal)
   {
      auto* live = DB::D3D11::GetShader(device.Get(), "XeGTAO_Temporal"_h);
      if (!live || !live->object || FAILED(live->object.As(&temporal_shader))) return false;
   }
   auto& scratch = state->scratch;
   if (!Resize(device.Get(), scratch, p)) return false;
   DB::D3D11::Texture ao[2] = {};
   for (unsigned i = 0; i < (p.denoise_passes > 1 || temporal ? 2u : 1u); ++i)
   {
      auto texture = DB::GetTexture(device.Get(), i ? "xegtao_ping"_h : "xegtao_ao"_h, p.width, p.height, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
      if (!texture || !texture->srv || !texture->uav) return false;
      ao[i] = *texture;
   }
   // This frame's, then the last one's
   DB::D3D11::Texture history[2] = {};
   bool restarts = temporal && temporal->reset;
   for (unsigned i = 0; i < (temporal ? 2u : 0u); ++i)
   {
      auto texture = DB::GetTexture(device.Get(), (p.noise_index + i) % 2 ? "xegtao_history_odd"_h : "xegtao_history_even"_h, p.width, p.height, DXGI_FORMAT_R16G16_UINT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
      if (!texture || !texture->srv || !texture->uav) return false;
      history[i] = *texture;
      restarts |= texture->created;
   }
   Luma::Draw::D3D11::StateStack stack{.mask = Luma::Draw::COMPUTE};
   stack.mask.constant_buffer_slots = {0, 1};
   stack.mask.sampler_slots = {0, 2};
   // StateStack saves the shader alone. Preserve dynamic-linkage instances too.
   stack.mask.shaders = {};
   ComPtr<ID3D11ComputeShader> previous;
   ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES] = {};
   UINT count = D3D11_SHADER_MAX_INTERFACES;
   context->CSGetShader(&previous, instances, &count);
   Luma::Draw::D3D11::Save(context, stack);
   TemporalPassConstants data = {.module = Parameters(p)};
   if (temporal) data = TemporalParameters(p, *temporal, motion_vectors != nullptr, restarts);
   context->UpdateSubresource(state->constants.Get(), 0, nullptr, &data, 0, 0);
   context->CSSetConstantBuffers(0, 1, state->constants.GetAddressOf());
   ID3D11SamplerState* samplers[] = {state->point.Get(), state->linear.Get()};
   context->CSSetSamplers(0, 2, samplers);
   const auto dispatch = [&](Pass pass, ID3D11ShaderResourceView* input, ID3D11UnorderedAccessView* dest) {
      ID3D11ShaderResourceView* inputs[] = {input, pass == Main ? normals : nullptr, pass == Main ? state->lut.Get() : nullptr};
      ID3D11UnorderedAccessView* outputs[] = {dest, nullptr, nullptr, nullptr, nullptr};
      if (pass == Prefilter)
         for (UINT i = 0; i < 5; ++i)
            outputs[i] = scratch.mips[i].Get();
      context->CSSetShaderResources(0, 3, inputs);
      context->CSSetUnorderedAccessViews(0, 5, outputs, nullptr);
      context->CSSetShader(shaders[pass].Get(), nullptr, 0);
      const auto groups = Groups(p, pass);
      context->Dispatch(groups[0], groups[1], groups[2]);
      ID3D11UnorderedAccessView* empty[5] = {};
      context->CSSetUnorderedAccessViews(0, 5, empty, nullptr);
   };
   dispatch(Prefilter, depth, nullptr);
   dispatch(Main, scratch.depth.Get(), ao[0].uav.Get());
   unsigned current = 0;
   if (temporal)
   {
      ID3D11ShaderResourceView* inputs[] = {ao[0].srv.Get(), history[1].srv.Get(), motion_vectors, depth};
      ID3D11UnorderedAccessView* outputs[] = {ao[1].uav.Get(), history[0].uav.Get()};
      ID3D11ShaderResourceView* no_inputs[4] = {};
      ID3D11UnorderedAccessView* no_outputs[2] = {};
      context->CSSetShaderResources(0, 4, inputs);
      context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
      context->CSSetShader(temporal_shader.Get(), nullptr, 0);
      const auto groups = Groups(p, Main);
      context->Dispatch(groups[0], groups[1], groups[2]);
      context->CSSetUnorderedAccessViews(0, 2, no_outputs, nullptr);
      context->CSSetShaderResources(0, 4, no_inputs);
      current = 1;
   }
   for (unsigned i = 1; i < p.denoise_passes; ++i)
   {
      dispatch(Denoise, ao[current].srv.Get(), ao[current ^ 1].uav.Get());
      current ^= 1;
   }
   dispatch(Final, ao[current].srv.Get(), output);
   Luma::Draw::D3D11::Restore(context, stack);
   context->CSSetShader(previous.Get(), instances, count);
   for (UINT i = 0; i < count; ++i)
      if (instances[i]) instances[i]->Release();
   return true;
}
} // namespace Luma::Effects::XeGTAO::D3D11
