#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/D3D12/D3D12SRBridge.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <string_view>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Draw/D3D12/D3D12ResourcePasses.hpp"
#include "Effects/SuperResolution/SRBridgeD3DClient.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "System/JobQueue.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"

namespace Luma::Effects::SR::D3D12::SRBridge {
namespace {
using namespace SR::Bridge;
using D3DClient::GetSharedFormat;
using D3DClient::HasDepth;
using Hooks::Lifetime::D3D12::Retain;
using Microsoft::WRL::ComPtr;
namespace Format = Utils::Format::DXGI;
constexpr auto& BINDINGS = INPUT_BINDINGS<ID3D12Resource>;
static_assert(BINDINGS.size() == TEXTURES);
constexpr size_t DEPTH = std::ranges::find(BINDINGS, &DrawInputs<ID3D12Resource>::depth_buffer, &InputBinding<ID3D12Resource>::field) - BINDINGS.begin();

const CommandStream* FindStream(ID3D12GraphicsCommandList* command_list)
{
   return Hooks::Lifetime::GetState<CommandStream>(command_list);
}

Refusal GetListRefusal()
{
   return {"the game's command list can't wait for the 64 bit helper"};
}

std::expected<D3D12_RESOURCE_DESC, Refusal> GetInputDesc(size_t binding, ID3D12Resource* input)
{
   const std::string_view name = Resources::Database::GetName(BINDINGS[binding].key);
   const D3D12_RESOURCE_DESC desc = input->GetDesc();
   if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
      return std::unexpected(Refusal{std::format("\"{}\" isn't a 2D texture", name)});
   if (desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1)
      return std::unexpected(Refusal{std::format("\"{}\" has {} layers and {} samples", name, desc.DepthOrArraySize, desc.SampleDesc.Count)});
   if (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
      return std::unexpected(Refusal{std::format("\"{}\" can't be read by shaders", name)});
   return desc;
}

// Releases the texture with a job, whoever lets go of it last: a draw, or a queue that is done with the lists, under its lock. AMD's driver takes up to tens of
// milliseconds for a shared one.
ComPtr<IUnknown> CreateLifetime(ComPtr<ID3D12Resource> texture)
{
   ComPtr<IUnknown> lifetime;
   lifetime.Attach(Hooks::Lifetime::CreateStateHolder(texture.Detach(), nullptr, [](void* state, const void*) {
      ComPtr<ID3D12Resource> released;
      released.Attach(static_cast<ID3D12Resource*>(state));
      System::Jobs::Queue(
         "Releasing textures",
         [released = std::move(released)]() mutable {
            Hooks::Scope::Guard scope;
            released.Reset(); // Here, as the job itself goes on the presenting thread
         },
         [] { return System::Jobs::Outcome(); });
   }));
   return lifetime;
}

// It's in COMMON between the draws, and so is the helper's side of it
struct Surface
{
   ID3D12Resource* shared = nullptr; // Of `lifetime`, which the lists retain in its place
   ComPtr<IUnknown> lifetime;
   Handle handle;
   UINT width = 0, height = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // The game's

   bool Create(ID3D12Device* device, const D3D12_RESOURCE_DESC& source, bool depth, bool output)
   {
      width = UINT(source.Width);
      height = source.Height;
      format = source.Format;
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
         .Width = width,
         .Height = height,
         .DepthOrArraySize = 1,
         .MipLevels = 1,
         .Format = GetSharedFormat(format, depth),
         .SampleDesc = {.Count = 1},
         .Flags = output || depth ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
      const char* step = "CreateCommittedResource";
      ComPtr<ID3D12Resource> texture;
      HRESULT hr = device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture));
      if (SUCCEEDED(hr))
      {
         shared = texture.Get();
         lifetime = CreateLifetime(std::move(texture));
         step = "CreateSharedHandle";
         hr = device->CreateSharedHandle(shared, nullptr, GENERIC_ALL, nullptr, handle.GetAddressOf());
      }
      if (FAILED(hr))
         Log::Warning("SR bridge: {} failed (hr=0x{:08X}, {}x{}, fmt={})", step, uint32_t(hr), width, height, int(desc.Format));
      return SUCCEEDED(hr);
   }
};

// Transitions that are reverted after the draw
struct Barriers
{
   std::vector<D3D12_RESOURCE_BARRIER> list;

   void Add(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
   {
      // A game can give the same texture for two inputs
      if (std::ranges::none_of(list, [&](const D3D12_RESOURCE_BARRIER& barrier) { return barrier.Transition.pResource == resource; }))
         list.push_back({.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}});
   }

   // Also reverses them, so the next call restores the states
   void Record(ID3D12GraphicsCommandList* command_list)
   {
      if (!list.empty())
         command_list->ResourceBarrier(UINT(list.size()), list.data());
      for (D3D12_RESOURCE_BARRIER& barrier : list)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   }
};

void Copy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* target, ID3D12Resource* source, UINT width, UINT height)
{
   const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = target, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   const D3D12_TEXTURE_COPY_LOCATION from = {.pResource = source, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   const D3D12_BOX area = {0, 0, 0, width, height, 1};
   command_list->CopyTextureRegion(&to, 0, 0, 0, &from, &area);
}

struct Connection : Helper
{
   Handle shared_fence;
   ComPtr<ID3D12Fence> fence;
   Surface surfaces[TEXTURES];
   ComPtr<ID3D12CommandQueue> queue; // The last draw's
   // Why the last draw failed. Neither one when something isn't ready yet.
   std::optional<Refusal> refusal; // Not the helper's failure
   bool is_lost = false;

   ~Connection() { Stop(); } // Before its handles go

   bool Start(ID3D12Device* device)
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
         FAILED(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, shared_fence.GetAddressOf())))
         return false;
      return Launch(device->GetAdapterLuid(), shared_fence.Get());
   }

   // The fence's values increase across all queues, so the next queue waits for the last draw. The last queue may still have to execute the list that copies
   // the output, so the textures are replaced. That list keeps the old ones alive.
   bool ChangeQueue(ID3D12CommandQueue* next)
   {
      if (queue.Get() == next)
         return true;
      if (message->input_value) // There was a draw
      {
         for (Surface& surface : surfaces)
            surface = Surface();
         if (const HRESULT hr = next->Wait(fence.Get(), message->input_value + 1); FAILED(hr))
         {
            Log::Warning("SR bridge: the next queue's Wait failed (hr=0x{:08X})", uint32_t(hr));
            return false;
         }
      }
      queue = next;
      return true;
   }

   // The lists that used the replaced ones keep them alive
   bool UpdateSurfaces(ID3D12Device* device, const std::array<ID3D12Resource*, TEXTURES>& sources)
   {
      bool changed = false;
      for (size_t i = 0; i < TEXTURES && !refusal; ++i)
      {
         Surface& surface = surfaces[i];
         if (!sources[i])
         {
            changed |= message->textures[i] != 0;
            surface = Surface();
            message->textures[i] = 0;
            continue;
         }
         const std::expected<D3D12_RESOURCE_DESC, Refusal> desc = GetInputDesc(i, sources[i]);
         if (!desc)
         {
            refusal = desc.error();
            break;
         }
         if (surface.shared && surface.width == desc->Width && surface.height == desc->Height && surface.format == desc->Format)
            continue;
         Surface replacement;
         if (!replacement.Create(device, *desc, HasDepth<ID3D12Resource>(i), BINDINGS[i].usage == InputUsage::Output))
         {
            refusal = {std::format("\"{}\" couldn't be shared with the 64 bit helper (see Luma.log)", Resources::Database::GetName(BINDINGS[i].key)), true};
            break;
         }
         surface = std::move(replacement);
         message->textures[i] = uintptr_t(surface.handle.Get());
         changed = true;
      }
      message->generation += changed;
      return !refusal;
   }

   // Only the render area: the rest of a dynamic resolution target is stale. False while the depth's shader compiles.
   bool CopyInputs(ID3D12GraphicsCommandList* command_list, const std::array<ID3D12Resource*, TEXTURES>& sources)
   {
      const auto is_dispatched = [&](size_t i) { return HasDepth<ID3D12Resource>(i) && surfaces[i].format != DXGI_FORMAT_R32_FLOAT; };
      ID3D12Resource* const dispatched = is_dispatched(DEPTH) ? sources[DEPTH] : nullptr;
      Barriers barriers;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (!sources[i] || BINDINGS[i].usage == InputUsage::Output)
            continue;
         Retain(command_list, surfaces[i].lifetime.Get());
         barriers.Add(surfaces[i].shared, D3D12_RESOURCE_STATE_COMMON, is_dispatched(i) ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST);
         if (!is_dispatched(i))
            barriers.Add(sources[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               sources[i] == dispatched ? D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE);
      }
      barriers.Record(command_list);
      bool copied = true;
      for (size_t i = 0; i < TEXTURES; ++i)
      {
         if (!sources[i] || BINDINGS[i].usage == InputUsage::Output)
            continue;
         const Surface& surface = surfaces[i];
         // The exposure isn't an image of the scene
         const bool image = BINDINGS[i].field != &DrawInputs<ID3D12Resource>::exposure;
         const UINT width = image ? std::min(surface.width, message->frame.width) : surface.width;
         const UINT height = image ? std::min(surface.height, message->frame.height) : surface.height;
         if (!is_dispatched(i))
         {
            Copy(command_list, surface.shared, sources[i], width, height);
            continue;
         }
         const Draw::D3D12::PassTexture source = {.resource = sources[i], .format = Format::GetDepthReadFormat(surface.format, false), .mips = 1};
         const Draw::D3D12::PassTexture target = {.resource = surface.shared};
         const Draw::D3D12::ResourceDispatch pass = {.name = "SR bridge depth",
            .shader = "CopyDepth_CS"_h,
            .inputs = {.sources = {&source, 1}},
            .outputs = {&target, 1},
            .groups = {(width + 7) / 8, (height + 7) / 8}};
         copied = Draw::D3D12::DispatchResources(command_list, pass);
      }
      barriers.Record(command_list);
      return copied;
   }

   bool Submit(ID3D12GraphicsCommandList* command_list, const DrawInputs<ID3D12Resource>& inputs)
   {
      refusal.reset();
      const CommandStream* const stream = FindStream(command_list);
      if (!stream)
      {
         refusal = GetListRefusal();
         return false;
      }
      std::array<ID3D12Resource*, TEXTURES> sources;
      for (size_t i = 0; i < TEXTURES; ++i)
         sources[i] = IsRead(Type(message->provider), BINDINGS[i].key) ? inputs.*BINDINGS[i].field : nullptr;
      ID3D12Device* const device = Hooks::Lifetime::D3D12::GetDevice(command_list);
      if (!device || !ChangeQueue(stream->queue) || !UpdateSurfaces(device, sources) || !CopyInputs(command_list, sources))
         return false;
      if (!stream->submit())
      {
         refusal = {"the command list couldn't be executed before the 64 bit helper's draw", true};
         return false;
      }
      // The caller may still use the inputs, whether the helper draws or not. The queue waits for the fence before this list.
      Retain(command_list, fence.Get());
      for (const InputBinding<ID3D12Resource>& binding : BINDINGS)
         if (ID3D12Resource* const input = inputs.*binding.field)
            Retain(command_list, input);
      is_lost = true;
      // Odd values publish the inputs, even values publish the output. The helper only replies after its queue has the signal of (value + 1), or ends
      // without a reply, so a wait on the GPU afterwards is safe.
      const uint64_t value = message->input_value ? message->input_value + 2 : 1;
      message->input_value = value;
      if (HRESULT hr = stream->queue->Signal(fence.Get(), value); FAILED(hr))
      {
         Log::Warning("SR bridge: the queue's Signal failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      if (!Request(Command::Draw, REPLY_TIMEOUT))
      {
         Log::Warning("SR bridge: no reply from helper for provider {} ({})", message->provider, DescribeExit());
         return false;
      }
      if (HRESULT hr = stream->queue->Wait(fence.Get(), value + 1); FAILED(hr))
      {
         Log::Warning("SR bridge: the queue's Wait failed (hr=0x{:08X})", uint32_t(hr));
         return false;
      }
      is_lost = false;
      if (!message->success)
         return true;
      const size_t output = std::ranges::find(BINDINGS, InputUsage::Output, &InputBinding<ID3D12Resource>::usage) - BINDINGS.begin();
      const Surface& surface = surfaces[output];
      Retain(command_list, surface.lifetime.Get());
      Barriers barriers;
      barriers.Add(surface.shared, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
      barriers.Add(inputs.output_color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
      barriers.Record(command_list);
      Copy(command_list, inputs.output_color, surface.shared, surface.width, surface.height);
      barriers.Record(command_list);
      return true;
   }
};
} // namespace

// One process per game device, serialized by D3D12SuperResolution's DeviceState mutex.
struct Session : HelperSession<Connection>
{
};

std::shared_ptr<Session> CreateSession(ID3D12Device* device)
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

bool Reconnect(Session& session, ID3D12Device* device)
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
   return session.IsPrepared(type);
}

bool IsPreparing(const Session& session, Type type)
{
   return session.IsPreparing(type);
}

std::expected<bool, Refusal> Prepare(Session& session, ID3D12GraphicsCommandList* command_list, Type type, const SettingsData& settings, const DrawParams& params, const DrawInputs<ID3D12Resource>& inputs)
{
   // No draw could use what the helper prepares without a stream
   if (!FindStream(command_list))
      return std::unexpected(GetListRefusal());
   return D3DClient::Prepare(session, type, settings, params, inputs, GetInputDesc);
}

void ReleaseTextures(Session& session)
{
   D3DClient::ReleaseTextures<ID3D12Resource>(session);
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

bool UpdateSettings(State& state, ID3D12GraphicsCommandList* command_list, const SettingsData& settings)
{
   if (!command_list || !state.session || !state.capabilities.supported)
      return false;
   state.settings = settings;
   return IsPrepared(*state.session, state.type);
}

bool Evaluate(State& state, ID3D12GraphicsCommandList* command_list, const DrawInputs<ID3D12Resource>& inputs, const DrawParams& params)
{
   if (!command_list || !HasRequiredInputs(inputs) || !state.session || !IsPrepared(*state.session, state.type))
      return false;
   Hooks::Scope::Guard scope;
   return D3DClient::Evaluate(state, params, [&](Connection& connection) { return connection.Submit(command_list, inputs); });
}

int GetJitterPhases(const State& state)
{
   return state.phases;
}
} // namespace Luma::Effects::SR::D3D12::SRBridge
#endif
