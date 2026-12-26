#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/D3D11/D3D11SRBridge.hpp"
#include "Effects/SuperResolution/SRBridgeSession.hpp"

#include <algorithm>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <format>
#include <utility>
#include <wrl/client.h>

#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"

namespace Luma::Effects::SR::Bridge {
namespace {
using Microsoft::WRL::ComPtr;
namespace Format = Utils::Format::DXGI;
constexpr uint64_t COPY_DEPTH_CS_HASH = "CopyDepth_CS"_h;
constexpr auto& BINDINGS = INPUT_BINDINGS<ID3D11Resource>;
static_assert(BINDINGS.size() == TEXTURES);

bool HasDepth(size_t binding)
{
   return BINDINGS[binding].field == &DrawInputs<ID3D11Resource>::depth_buffer;
}

DXGI_FORMAT GetSharedFormat(DXGI_FORMAT source, bool depth)
{
   return depth ? DXGI_FORMAT_R32_FLOAT : Format::GetDefaultTyped(source);
}

struct Surface
{
   ComPtr<ID3D11Texture2D> shared;
   Handle handle;
   ComPtr<ID3D11Texture2D> readable_depth;
   ComPtr<ID3D11ShaderResourceView> srv;
   ComPtr<ID3D11UnorderedAccessView> uav;
   UINT width = 0, height = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

   bool Create(ID3D11Device* device, D3D11_TEXTURE2D_DESC desc, bool depth, bool output)
   {
      width = desc.Width;
      height = desc.Height;
      format = desc.Format;
      desc.MipLevels = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.CPUAccessFlags = 0;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      auto fail = [&](const char* step, HRESULT hr, DXGI_FORMAT fmt) {
         Log::Warning("SR bridge: {} failed (hr=0x{:08X}, {}x{}, fmt={})", step, uint32_t(hr), width, height, int(fmt));
         return false;
      };
      // A typed DSV (or depth without SRV binding) cannot be sampled directly.
      // Copy the bits into its typeless family before reading only the depth plane.
      if (depth && format != DXGI_FORMAT_R32_FLOAT)
      {
         desc.MiscFlags = 0;
         desc.Format = Format::GetTypeless(format);
         D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
         view.Format = Format::GetDepthReadFormat(format, false);
         view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         view.Texture2D.MipLevels = 1;
         if (HRESULT hr = device->CreateTexture2D(&desc, nullptr, &readable_depth); FAILED(hr))
            return fail("CreateTexture2D(readable_depth)", hr, desc.Format);
         if (HRESULT hr = device->CreateShaderResourceView(readable_depth.Get(), &view, &srv); FAILED(hr))
            return fail("CreateShaderResourceView(depth)", hr, view.Format);
      }
      desc.Format = GetSharedFormat(format, depth);
      if (output || srv)
         desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
      desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
      if (HRESULT hr = device->CreateTexture2D(&desc, nullptr, &shared); FAILED(hr))
         return fail("CreateTexture2D(shared)", hr, desc.Format);
      ComPtr<IDXGIResource1> resource;
      if (HRESULT hr = shared.As(&resource); FAILED(hr))
         return fail("QueryInterface(IDXGIResource1)", hr, desc.Format);
      if (HRESULT hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, handle.GetAddressOf()); FAILED(hr))
         return fail("CreateSharedHandle", hr, desc.Format);
      if (srv)
         if (HRESULT hr = device->CreateUnorderedAccessView(shared.Get(), nullptr, &uav); FAILED(hr))
            return fail("CreateUnorderedAccessView(depth)", hr, desc.Format);
      return true;
   }

   // Only the render area: the rest of a dynamic resolution target is stale
   void CopyInput(ID3D11DeviceContext* context, ID3D11Resource* source, UINT render_width, UINT render_height, ID3D11ComputeShader* shader)
   {
      const UINT area_width = (std::min)(width, render_width), area_height = (std::min)(height, render_height);
      if (!srv)
      {
         const D3D11_BOX area = {0, 0, 0, area_width, area_height, 1};
         context->CopySubresourceRegion(shared.Get(), 0, 0, 0, 0, source, 0, &area);
         return;
      }
      // D3D11 copies a depth stencil whole
      context->CopySubresourceRegion(readable_depth.Get(), 0, 0, 0, 0, source, 0, nullptr);
      // D3D11SuperResolution saves and restores both graphics and compute state.
      context->OMSetRenderTargets(0, nullptr, nullptr);
      context->CSSetShader(shader, nullptr, 0);
      context->CSSetShaderResources(0, 1, srv.GetAddressOf());
      context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
      context->Dispatch((area_width + 7) / 8, (area_height + 7) / 8, 1);
      ID3D11ShaderResourceView* no_srv = nullptr;
      ID3D11UnorderedAccessView* no_uav = nullptr;
      context->CSSetShaderResources(0, 1, &no_srv);
      context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
   }
};

std::expected<ComPtr<ID3D11DeviceContext4>, Refusal> GetImmediate(ID3D11DeviceContext* context)
{
   if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return std::unexpected(Refusal{"the game draws on a deferred context"});
   ComPtr<ID3D11DeviceContext4> immediate;
   if (HRESULT hr = context->QueryInterface(IID_PPV_ARGS(&immediate)); FAILED(hr))
      return std::unexpected(Refusal{std::format("the game's context has no fences (0x{:08X})", uint32_t(hr))});
   return immediate;
}

std::expected<D3D11_TEXTURE2D_DESC, Refusal> GetInputDesc(size_t binding, ID3D11Resource* input)
{
   const std::string_view name = Resources::Database::GetName(BINDINGS[binding].key);
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(input->QueryInterface(IID_PPV_ARGS(&texture))))
      return std::unexpected(Refusal{std::format("\"{}\" isn't a 2D texture", name)});
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);
   if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1)
      return std::unexpected(Refusal{std::format("\"{}\" has {} layers and {} samples", name, desc.ArraySize, desc.SampleDesc.Count)});
   return desc;
}

struct Connection : Helper
{
   Handle shared_fence;
   ComPtr<ID3D11Fence> fence;
   Surface surfaces[TEXTURES];
   // Why the last draw failed. Neither one when something isn't ready yet.
   std::optional<Refusal> refusal; // The helper has no part in it
   bool is_lost = false;

   ~Connection() { Stop(); } // Before its handles go

   bool Start(ID3D11Device* device)
   {
      ComPtr<IDXGIDevice> dxgi;
      ComPtr<IDXGIAdapter> adapter;
      DXGI_ADAPTER_DESC desc = {};
      ComPtr<ID3D11Device5> device5;
      if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
         FAILED(adapter->GetDesc(&desc)) || FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) ||
         FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
         FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, shared_fence.GetAddressOf())))
         return false;
      return Launch(desc.AdapterLuid, shared_fence.Get());
   }

   bool CopyInputs(ID3D11Device* device, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs)
   {
      struct GenerationGuard
      {
         Message* message;
         bool changed = false;

         ~GenerationGuard()
         {
            if (changed)
               ++message->generation;
         }
      } guard{message};

      for (size_t i = 0; i < TEXTURES; ++i)
      {
         auto& surface = surfaces[i];
         const auto& binding = BINDINGS[i];
         ID3D11Resource* const source = IsRead(Type(message->provider), binding.key) ? inputs.*binding.field : nullptr;
         if (!source)
         {
            if (surface.shared)
            {
               surface = Surface();
               message->textures[i] = 0;
               guard.changed = true;
            }
            continue;
         }
         const std::expected<D3D11_TEXTURE2D_DESC, Refusal> found = GetInputDesc(i, source);
         if (!found)
         {
            refusal = found.error();
            return false;
         }
         const D3D11_TEXTURE2D_DESC& desc = *found;
         const bool output = binding.usage == InputUsage::Output;
         if (!surface.shared || surface.width != desc.Width || surface.height != desc.Height || surface.format != desc.Format)
         {
            Surface replacement;
            if (!replacement.Create(device, desc, HasDepth(i), output))
            {
               refusal = {std::format("\"{}\" couldn't be shared with the 64 bit helper (see Luma.log)", Resources::Database::GetName(binding.key)), true};
               return false;
            }
            surface = std::move(replacement);
            message->textures[i] = uintptr_t(surface.handle.Get());
            guard.changed = true;
         }
         ID3D11ComputeShader* depth_copy_cs = nullptr;
         if (surface.srv)
         {
            const auto* live_cs = Resources::Database::D3D11::GetShader(device, COPY_DEPTH_CS_HASH);
            if (!live_cs || !live_cs->object)
               return false; // Still compiling
            depth_copy_cs = static_cast<ID3D11ComputeShader*>(live_cs->object.Get());
         }
         if (!output)
         {
            // The exposure isn't an image of the scene
            const bool image = binding.field != &DrawInputs<ID3D11Resource>::exposure;
            surface.CopyInput(context, source, image ? message->frame.width : desc.Width, image ? message->frame.height : desc.Height, depth_copy_cs);
         }
      }
      return true;
   }

   bool Submit(ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs)
   {
      refusal.reset();
      const std::expected<ComPtr<ID3D11DeviceContext4>, Refusal> found = GetImmediate(context);
      if (!found)
      {
         refusal = found.error();
         return false;
      }
      ID3D11DeviceContext4* const immediate = found->Get();
      ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      if (!CopyInputs(device.Get(), context, inputs))
         return false;
      is_lost = true;
      // Odd values publish the inputs, even values publish the output. The helper only
      // signals reply after queuing and flushing fence (value + 1) on its D3D11 device
      // (exiting without setting reply on failure), so a GPU-side wait afterwards is safe.
      const uint64_t value = message->input_value ? message->input_value + 2 : 1;
      message->input_value = value;
      if (HRESULT hr = immediate->Signal(fence.Get(), value); FAILED(hr))
      {
         Log::Warning("SR bridge: immediate->Signal failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      context->Flush();
      if (!Request(Command::Draw, REPLY_TIMEOUT))
      {
         DWORD code = 0;
         GetExitCodeProcess(process.Get(), &code);
         Log::Warning("SR bridge: no reply from helper for provider {} ({})", message->provider, DescribeExitCode(code));
         return false;
      }
      if (HRESULT hr = immediate->Wait(fence.Get(), value + 1); FAILED(hr))
      {
         Log::Warning("SR bridge: immediate->Wait failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      if (message->success)
         for (size_t i = 0; i < TEXTURES; ++i)
            if (BINDINGS[i].usage == InputUsage::Output)
               context->CopySubresourceRegion(inputs.output_color, 0, 0, 0, 0, surfaces[i].shared.Get(), 0, nullptr);
      is_lost = false;
      return true;
   }
};
} // namespace

// One process per game device, serialized by D3D11SuperResolution's DeviceState mutex.
struct Session : HelperSession<Connection>
{
};

std::shared_ptr<Session> CreateSession(ID3D11Device* device)
{
   auto session = std::make_shared<Session>();
   Reconnect(*session, device);
   return session;
}

bool Connected(const Session& session)
{
   return session.IsConnected();
}

std::string GetStatus(const Session& session)
{
   return session.GetStatus();
}

bool Reconnect(Session& session, ID3D11Device* device)
{
   session.IsIdle(); // The loss of a helper that prepared something is counted, before another starts
   return device && session.Connect([device](Connection& connection) { return connection.Start(device); });
}

bool Initialize(State& state, Type type)
{
   state.type = type;
   state.capabilities = {};
   if (!state.session || !Connected(*state.session))
      return false;
   state.capabilities = GetCapabilities(*state.session->connection->message, type);
   return state.capabilities.supported;
}

bool IsPrepared(const Session& session, Type type)
{
   return Connected(session) && session.connection->prepared && session.connection->prepared->type == type;
}

bool IsPreparing(const Session& session, Type type)
{
   return session.connection && session.connection->preparing && session.connection->preparing->type == type;
}

std::expected<bool, Refusal> Prepare(Session& session, ID3D11DeviceContext* context, Type type, const SettingsData& settings, const DrawParams& params, const DrawInputs<ID3D11Resource>& inputs)
{
   // The helper isn't asked for what no draw could give it
   if (const auto immediate = GetImmediate(context); !immediate)
      return std::unexpected(immediate.error());
   Preparation wanted = {.type = type, .settings = settings};
   for (size_t i = 0; i < TEXTURES; i++)
   {
      ID3D11Resource* const input = inputs.*BINDINGS[i].field;
      if (!input || !IsRead(type, BINDINGS[i].key))
         continue;
      const std::expected<D3D11_TEXTURE2D_DESC, Refusal> desc = GetInputDesc(i, input);
      if (!desc)
         return std::unexpected(desc.error());
      wanted.textures[i] = {desc->Width, desc->Height, uint32_t(GetSharedFormat(desc->Format, HasDepth(i)))};
   }
   if (!session.IsIdle() || !Connected(session))
      return false;
   return session.preparations.Ask(*session.connection, wanted, params, GetTickCount64()).transform_error([](std::string&& reason) { return Refusal{std::move(reason), true}; });
}

void Deinit(State& state)
{
   state = {};
}

void ReleaseResources(State& state)
{
   if (state.session)
      state.session->connection.reset();
}

bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings)
{
   if (!context || !state.session || !state.capabilities.supported)
      return false;
   state.settings = settings;
   return IsPrepared(*state.session, state.type);
}

bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params)
{
   if (!context || !HasRequiredInputs(inputs) || !state.session || !IsPrepared(*state.session, state.type))
      return false;
   auto& connection = *state.session->connection;
   auto& message = *connection.message;
   SetFrame(message, state.type, state.settings, params);
   if (!connection.Submit(context, inputs))
   {
      state.refusal = std::move(connection.refusal);
      if (connection.is_lost)
      {
         state.session->DropFailed();
         if (state.session->attempts.HasGivenUp())
         {
            state.refusal = {std::string(GAVE_UP)};
         }
      }
      return false;
   }
   state.phases = int(message.phases);
   state.capabilities.supported = message.providers[message.provider].supported != 0;
   if (message.success != 0)
   {
      state.session->attempts.OnFrame();
      return true;
   }
   state.refusal = {GetFailure(state.settings), true};
   return false;
}

int GetJitterPhases(const State& state)
{
   return state.phases;
}
} // namespace Luma::Effects::SR::Bridge
#endif
