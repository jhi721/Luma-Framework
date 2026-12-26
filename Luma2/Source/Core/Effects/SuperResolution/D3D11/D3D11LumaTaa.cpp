#include "Effects/SuperResolution/D3D11/D3D11LumaTaa.hpp"

#include <cstring>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma::Effects::SR::D3D11::LumaTaa {
namespace {
using Microsoft::WRL::ComPtr;
using namespace SR::LumaTaa;
namespace Format = Utils::Format::DXGI;

bool CreateTexture(ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height, DXGI_FORMAT format, Texture& texture)
{
   const CD3D11_TEXTURE2D_DESC desc(format, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
   ComPtr<ID3D11Texture2D> resource;
   if (FAILED(device->CreateTexture2D(&desc, nullptr, &resource)) || FAILED(device->CreateShaderResourceView(resource.Get(), nullptr, &texture.srv)) ||
      FAILED(device->CreateUnorderedAccessView(resource.Get(), nullptr, &texture.uav)))
      return false;
   if (Format::IsInteger(format))
      context->ClearUnorderedAccessViewUint(texture.uav.Get(), std::array<UINT, 4>().data());
   else
      context->ClearUnorderedAccessViewFloat(texture.uav.Get(), std::array<FLOAT, 4>().data());
   return true;
}

bool CreateResources(ID3D11Device* device, ID3D11DeviceContext* context, const SettingsData& settings, Resources& resources)
{
   const UINT width = settings.output_width, height = settings.output_height;
   const CD3D11_BUFFER_DESC cbuffer_desc(sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
   CD3D11_SAMPLER_DESC sampler_desc(D3D11_DEFAULT);
   if (FAILED(device->CreateBuffer(&cbuffer_desc, nullptr, &resources.cbuffer)) || FAILED(device->CreateSamplerState(&sampler_desc, &resources.sampler)))
      return false;
   const UINT history_scale = HasHistory2x(settings) ? 2 : 1;
   for (Texture& texture : resources.history)
      if (!CreateTexture(device, context, width * history_scale, height * history_scale, DXGI_FORMAT_R16G16B16A16_FLOAT, texture))
         return false;
   for (Texture& texture : resources.locks)
      if (!CreateTexture(device, context, width, height, settings.luma_taa_quality >= MEDIUM_QUALITY ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, texture))
         return false;
   if (HasRepeatCheck(settings))
      for (Texture& texture : resources.samples)
         if (!CreateTexture(device, context, width, height, DXGI_FORMAT_R16_UINT, texture))
            return false;
   if (HasResurrection(settings))
   {
      // The first draw's reset clears it
      const CD3D11_BUFFER_DESC desc(width * height * RESURRECTION_STRIDE, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, RESURRECTION_STRIDE);
      ComPtr<ID3D11Buffer> buffer;
      if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer)) || FAILED(device->CreateUnorderedAccessView(buffer.Get(), nullptr, &resources.resurrection)))
         return false;
   }
   return true;
}

// A view's format when the resource's own can't have one, else UNKNOWN
DXGI_FORMAT GetViewFormat(ID3D11Resource* resource)
{
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
      return DXGI_FORMAT_UNKNOWN;
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);
   const DXGI_FORMAT format = Format::GetDefaultTyped(desc.Format);
   return format == desc.Format ? DXGI_FORMAT_UNKNOWN : format;
}

// A view keeps its resource alive, so a cached one can't match a new resource at a recycled address
template <typename View>
bool IsViewOf(const ComPtr<View>& view, ID3D11Resource* resource)
{
   if (!view)
      return false;
   ComPtr<ID3D11Resource> viewed;
   view->GetResource(&viewed);
   return viewed.Get() == resource;
}

bool UpdateView(ID3D11Device* device, ID3D11Resource* resource, ComPtr<ID3D11ShaderResourceView>& srv)
{
   if (IsViewOf(srv, resource))
      return true;
   const CD3D11_SHADER_RESOURCE_VIEW_DESC desc(D3D11_SRV_DIMENSION_TEXTURE2D, GetViewFormat(resource));
   return SUCCEEDED(device->CreateShaderResourceView(resource, desc.Format == DXGI_FORMAT_UNKNOWN ? nullptr : &desc, srv.ReleaseAndGetAddressOf()));
}

bool UpdateView(ID3D11Device* device, ID3D11Resource* resource, ComPtr<ID3D11UnorderedAccessView>& uav)
{
   if (IsViewOf(uav, resource))
      return true;
   const CD3D11_UNORDERED_ACCESS_VIEW_DESC desc(D3D11_UAV_DIMENSION_TEXTURE2D, GetViewFormat(resource));
   return SUCCEEDED(device->CreateUnorderedAccessView(resource, desc.Format == DXGI_FORMAT_UNKNOWN ? nullptr : &desc, uav.ReleaseAndGetAddressOf()));
}
} // namespace

bool Init(State& state, ID3D11Device* device)
{
   Deinit(state);
   state.capabilities.initialized = true;
   if (!device || !GetOptions().luma_taa)
      return false;
   if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
   {
      Log::Warning("SR: Luma TAA requires feature level 11.0 (device is 0x{:X})", uint32_t(device->GetFeatureLevel()));
      return false;
   }
   state.capabilities.supported = true;
   return true;
}

void Deinit(State& state)
{
   state = {};
}

void ReleaseResources(State& state)
{
   state.resources = {};
   state.color.Reset();
   state.depth.Reset();
   state.motion_vectors.Reset();
   state.reactive_mask.Reset();
   state.output.Reset();
   state.history.valid = false;
   state.settings = {};
}

bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings)
{
   if (!context || !state.capabilities.supported)
      return false;
   if (!Supports(settings))
   {
      state.refusal = {"the render resolution is above the output's"};
      return false;
   }
   if (state.resources.cbuffer && SharesResources(state.settings, settings))
   {
      state.settings = settings;
      return true;
   }
   // Each quality level has its own resources, and another level's locks mean nothing here: start over
   ReleaseResources(state);
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (!CreateResources(device.Get(), context, settings, state.resources))
   {
      ReleaseResources(state);
      state.refusal = {"the device has no memory for its textures", true};
      return false;
   }
   state.settings = settings;
   return true;
}

bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params)
{
   const SettingsData& settings = state.settings;
   if (!context || !state.resources.cbuffer || !HasRequiredInputs(inputs))
      return false;
   if (!Supports(settings, params))
   {
      state.refusal = {"the draw's render resolution isn't one that the game announced", true}; // It may announce it a frame later
      return false;
   }
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   const Shaders::D3D11::Live* const shader = ::Luma::Resources::Database::D3D11::GetShader(device.Get(), GetShaderHash(settings));
   if (!shader || !shader->object)
   {
      // Still compiling: the game's own draw runs meanwhile
      state.history.valid = false;
      return false;
   }

   if (!UpdateView(device.Get(), inputs.source_color, state.color) || !UpdateView(device.Get(), inputs.depth_buffer, state.depth) ||
      !UpdateView(device.Get(), inputs.motion_vectors, state.motion_vectors) || !UpdateView(device.Get(), inputs.output_color, state.output))
   {
      state.refusal = {"the device made no views of the game's images", true};
      return false;
   }
   if (!inputs.bias_mask || !UpdateView(device.Get(), inputs.bias_mask, state.reactive_mask))
      state.reactive_mask.Reset();

   Resources& resources = state.resources;
   D3D11_MAPPED_SUBRESOURCE mapped = {};
   if (FAILED(context->Map(resources.cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
   {
      state.refusal = {"its constants couldn't be written", true};
      return false;
   }
   const Constants constants = BeginDraw(state.history, settings, params, state.reactive_mask != nullptr);
   std::memcpy(mapped.pData, &constants, sizeof(constants));
   context->Unmap(resources.cbuffer.Get(), 0);

   // D3D11SuperResolution saves and restores both graphics and compute state. A scene left bound as a render target would read as black.
   context->OMSetRenderTargets(0, nullptr, nullptr);
   const uint32_t write = state.history.GetWriteIndex();
   const auto sample = [&](uint32_t draws_ago) -> const Texture& { return resources.samples[state.history.GetSampleIndex(draws_ago)]; };
   ID3D11ShaderResourceView* const srvs[SRV_COUNT] = {state.color.Get(), state.depth.Get(), state.motion_vectors.Get(), resources.history[write ^ 1].srv.Get(),
      sample(JITTER_PHASES).srv.Get(), resources.locks[write ^ 1].srv.Get(), sample(1).srv.Get(), state.reactive_mask.Get()};
   ID3D11UnorderedAccessView* const uavs[UAV_COUNT] = {resources.history[write].uav.Get(), state.output.Get(), resources.resurrection.Get(),
      resources.locks[write].uav.Get(), sample(0).uav.Get()};
   context->CSSetConstantBuffers(0, 1, resources.cbuffer.GetAddressOf());
   context->CSSetSamplers(0, 1, resources.sampler.GetAddressOf());
   context->CSSetShaderResources(0, SRV_COUNT, srvs);
   context->CSSetUnorderedAccessViews(0, UAV_COUNT, uavs, nullptr);
   context->CSSetShader(static_cast<ID3D11ComputeShader*>(shader->object.Get()), nullptr, 0);
   context->Dispatch((settings.output_width + 7) / 8, (settings.output_height + 7) / 8, 1);
   ID3D11ShaderResourceView* const no_srvs[SRV_COUNT] = {};
   ID3D11UnorderedAccessView* const no_uavs[UAV_COUNT] = {};
   context->CSSetShaderResources(0, SRV_COUNT, no_srvs);
   context->CSSetUnorderedAccessViews(0, UAV_COUNT, no_uavs, nullptr);
   SR::LumaTaa::FinishDraw(state.history);
   return true;
}

int GetJitterPhases(const State& state)
{
   return ComputeJitterPhases(state.settings);
}
} // namespace Luma::Effects::SR::D3D11::LumaTaa
