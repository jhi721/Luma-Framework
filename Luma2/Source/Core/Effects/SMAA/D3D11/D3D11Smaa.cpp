#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"

#include "Effects/SMAA/SmaaModule.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Trace/Trace.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace D3D11 {
namespace {
struct States
{
   Microsoft::WRL::ComPtr<ID3D11SamplerState> linear, point;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilState> write_mask, test_mask;
};

// Which of the two T2x targets this frame writes, flipped by every resolve
struct T2xState
{
   uint32_t current = 0;
};

States* GetStates(ID3D11Device* device)
{
   return Hooks::Lifetime::GetOrCreateState<States>(device, [&]() -> States* {
      auto result = std::make_unique<States>();
      D3D11_SAMPLER_DESC desc = {};
      desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.MaxAnisotropy = 1;
      desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
      if (FAILED(device->CreateSamplerState(&desc, &result->linear)))
         return nullptr;
      desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
      if (FAILED(device->CreateSamplerState(&desc, &result->point)))
         return nullptr;
      D3D11_DEPTH_STENCIL_DESC depth = {.DepthEnable = TRUE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, .DepthFunc = D3D11_COMPARISON_ALWAYS};
      if (FAILED(device->CreateDepthStencilState(&depth, &result->write_mask)))
         return nullptr;
      depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
      depth.DepthFunc = D3D11_COMPARISON_EQUAL;
      if (FAILED(device->CreateDepthStencilState(&depth, &result->test_mask)))
         return nullptr;
      return result.release();
   });
}

bool Matches(ID3D11ShaderResourceView* view, ID3D11Resource* target, const D3D11_TEXTURE2D_DESC& size)
{
   if (!view)
      return true;
   D3D11_SHADER_RESOURCE_VIEW_DESC desc;
   view->GetDesc(&desc);
   Microsoft::WRL::ComPtr<ID3D11Resource> resource;
   view->GetResource(&resource);
   if (resource.Get() == target || desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Texture2D.MostDetailedMip != 0)
      return false;
   D3D11_TEXTURE2D_DESC input;
   static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&input);
   return input.Width == size.Width && input.Height == size.Height;
}
} // namespace

void ReleaseDeviceObjects(ID3D11Device* device)
{
   Hooks::Lifetime::RemoveState<States>(device);
   Hooks::Lifetime::RemoveState<T2xState>(device);
}

bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, const Options& options,
   ID3D11ShaderResourceView* edge_source, ID3D11ShaderResourceView* predication, const TemporalInputs& temporal)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !context || !source || !target)
      return false;
   D3D11_RENDER_TARGET_VIEW_DESC view;
   target->GetDesc(&view);
   // dgVoodoo's views are single slice arrays
   const bool single_slice = view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY && view.Texture2DArray.MipSlice == 0 && view.Texture2DArray.ArraySize == 1;
   if (!single_slice && (view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice != 0))
      return false;
   Microsoft::WRL::ComPtr<ID3D11Resource> output;
   target->GetResource(&output);
   D3D11_TEXTURE2D_DESC size;
   static_cast<ID3D11Texture2D*>(output.Get())->GetDesc(&size);
   for (auto* input : {source, edge_source, predication, temporal.velocity})
      if (!Matches(input, output.Get(), size))
         return false;
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   namespace DB = Resources::Database;
   const uint64_t hashes[] = {
      "SMAA_Edge_VS"_h,
      "SMAA_Edge_PS"_h,
      "SMAA_Weights_VS"_h,
      temporal.velocity ? temporal.weights_shader : "SMAA_Weights_PS"_h,
      "SMAA_Blend_VS"_h,
      temporal.velocity ? temporal.blend_shader : "SMAA_Blend_PS"_h,
   };
   const Shaders::D3D11::Live* shaders[std::size(hashes)];
   for (size_t i = 0; i < std::size(hashes); ++i)
   {
      shaders[i] = DB::D3D11::GetShader(device.Get(), hashes[i]);
      if (!shaders[i] || !shaders[i]->object)
         return false;
   }
   Hooks::Scope::Guard scope;
   const auto area = DB::FindTexture(device.Get(), options.area_texture == AreaTexture::SharpU ? "smaa_area_tex_sharp_u"_h : "smaa_area_tex"_h);
   const auto search = DB::FindTexture(device.Get(), "smaa_search_tex"_h);
   constexpr UINT FLAGS = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   const auto edges = DB::GetTexture(device.Get(), "smaa_edges"_h, size.Width, size.Height, DXGI_FORMAT_R8G8_UNORM, FLAGS);
   const auto weights = DB::GetTexture(device.Get(), "smaa_weights"_h, size.Width, size.Height, DXGI_FORMAT_R8G8B8A8_UNORM, FLAGS);
   // The pixels with an edge, at the passes' depth of zero
   const auto mask = DB::GetTexture(device.Get(), "smaa_mask"_h, size.Width, size.Height, DXGI_FORMAT_D16_UNORM, D3D11_BIND_DEPTH_STENCIL);
   if (!area || !search || !edges || !weights || !mask || !mask->dsv)
      return false;
   const States* states = GetStates(device.Get());
   if (!states)
      return false;

   Luma::Draw::D3D11::StateStack stack{.mask = Luma::Draw::FULL_GRAPHICS};
   stack.mask.shaders.Set(ShaderStage::Geometry).Set(ShaderStage::Hull).Set(ShaderStage::Domain);
   stack.mask.sampler_slots = {0, 2};
   Luma::Draw::D3D11::Save(context, stack);
   // A game's viewport or scissor can still cover only a part of this render target.
   const D3D11_VIEWPORT viewport = {0, 0, float(size.Width), float(size.Height), 0, 1};
   context->RSSetViewports(1, &viewport);
   context->RSSetState(nullptr);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   context->GSSetShader(nullptr, nullptr, 0);
   context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
   ID3D11SamplerState* const samplers[] = {states->linear.Get(), states->point.Get()};
   context->PSSetSamplers(0, 2, samplers);
   const auto parameters = Parameters(size.Width, size.Height, options, predication != nullptr);
   const auto pass = [&](size_t i, ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* first, ID3D11ShaderResourceView* second, ID3D11ShaderResourceView* third = nullptr, ID3D11DepthStencilState* mask_state = nullptr) {
      context->OMSetRenderTargets(1, &rtv, mask_state ? mask->dsv.Get() : nullptr);
      context->OMSetDepthStencilState(mask_state, 0);
      ID3D11ShaderResourceView* inputs[] = {first, second, third};
      context->PSSetShaderResources(0, 3, inputs);
      context->VSSetShader(static_cast<ID3D11VertexShader*>(shaders[i]->object.Get()), nullptr, 0);
      context->PSSetShader(static_cast<ID3D11PixelShader*>(shaders[i + 1]->object.Get()), nullptr, 0);
      auto custom = parameters;
      if (temporal.velocity && i == 2)
         custom.custom_data_4 = temporal.subsample;
      DB::D3D11::BindRequested(context, ShaderStage::Vertex, *shaders[i]->compiled, custom);
      DB::D3D11::BindRequested(context, ShaderStage::Pixel, *shaders[i + 1]->compiled, custom);
      context->Draw(4, 0);
      Trace::Capture::RecordLumaPass(context, DB::GetName(hashes[i + 1]), hashes[i + 1]);
   };
   constexpr float NO_EDGES[4] = {};
   context->ClearRenderTargetView(edges->rtv.Get(), NO_EDGES);
   context->ClearRenderTargetView(weights->rtv.Get(), NO_EDGES);
   context->ClearDepthStencilView(mask->dsv.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
   pass(0, edges->rtv.Get(), edge_source ? edge_source : source, predication, nullptr, states->write_mask.Get());
   pass(2, weights->rtv.Get(), edges->srv.Get(), area->srv.Get(), search->srv.Get(), states->test_mask.Get());
   pass(4, target, source, weights->srv.Get(), temporal.velocity);
   Luma::Draw::D3D11::Restore(context, stack);
   return true;
}

bool DrawT2x(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, const T2xInputs& inputs, const Options& options,
   ID3D11ShaderResourceView* edge_source, ID3D11ShaderResourceView* predication)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !context || !source || !target || !inputs.velocity)
      return false;
   Microsoft::WRL::ComPtr<ID3D11Resource> output;
   target->GetResource(&output);
   Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
   if (FAILED(output.As(&texture)))
      return false;
   D3D11_TEXTURE2D_DESC size;
   texture->GetDesc(&size);
   // The inputs are Draw's to check, but for the resolve's target
   for (auto* input : {source, inputs.velocity})
      if (!Matches(input, output.Get(), size))
         return false;
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   namespace DB = Resources::Database;
   Hooks::Scope::Guard scope;
   const States* states = GetStates(device.Get());
   T2xState* state = Hooks::Lifetime::GetOrCreateState<T2xState>(device.Get(), [] { return new T2xState(); });
   if (!states || !state || !DB::HasShader(device.Get(), "SMAA_T2x_Resolve_PS"_h))
      return false;
   constexpr uint64_t HISTORY[] = {"smaa_t2x_a"_h, "smaa_t2x_b"_h};
   constexpr UINT FLAGS = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   // Linear color, the velocity's length in alpha
   const auto current = DB::GetTexture(device.Get(), HISTORY[state->current], size.Width, size.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, FLAGS);
   const auto previous = DB::GetTexture(device.Get(), HISTORY[state->current ^ 1], size.Width, size.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, FLAGS);
   if (!current || !previous ||
      !Draw(context, source, current->rtv.Get(), options, edge_source, predication, {"SMAA_T2x_Weights_PS"_h, "SMAA_T2x_Blend_PS"_h, inputs.velocity, inputs.subsample})) return false;

   // DrawFullscreen binds and restores t0 and s0
   Luma::Draw::D3D11::StateStack stack{.mask = {.shader_resources = Luma::Draw::PIXEL, .shader_resource_slots = {1, 2}, .samplers = Luma::Draw::PIXEL, .sampler_slots = {1, 1}}};
   Luma::Draw::D3D11::Save(context, stack);
   const bool valid = inputs.history_valid && !previous->created && !current->created;
   ID3D11ShaderResourceView* const resources[] = {valid ? previous->srv.Get() : current->srv.Get(), inputs.velocity};
   context->PSSetShaderResources(1, 2, resources);
   context->PSSetSamplers(1, 1, states->point.GetAddressOf());
   const bool drawn = Luma::Draw::D3D11::DrawFullscreen(context, {
                                                                    .shaders = {.name = "SMAA T2x Resolve", .vertex_shader = "Copy_VS"_h, .pixel_shader = "SMAA_T2x_Resolve_PS"_h, .custom = Parameters(size.Width, size.Height, options, false)},
                                                                    .source = current->srv.Get(),
                                                                    .target = target,
                                                                    .sampler = states->linear.Get(),
                                                                 });
   Luma::Draw::D3D11::Restore(context, stack);
   if (drawn)
      state->current ^= 1;
   return drawn;
}
} // namespace D3D11
} // namespace SMAA
} // namespace Effects
} // namespace Luma
