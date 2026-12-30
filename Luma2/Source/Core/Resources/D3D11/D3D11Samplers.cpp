#include "Resources/D3D11/D3D11Samplers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Common/LookupCache.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Utils/Debug.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Samplers {
namespace D3D11 {
namespace {
constexpr uint32_t NO_GENERATION = UINT32_MAX;

struct SamplerState;

// Mirror substitution replaces the pointer passed to D3D11, so the context never AddRefs the game's sampler.
// Wrappers like dgVoodoo2 keep raw cached pointers expecting that binding ref, so we hold it here per stage/slot.
class BoundSamplers
{
public:
   explicit BoundSamplers(ID3D11DeviceContext* context) : is_deferred(context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED) {}

   ~BoundSamplers() { Clear(); }

   ID3D11SamplerState* Get(ShaderStage stage, UINT slot) const { return slots[size_t(stage)][slot]; }

   void Set(ShaderStage stage, UINT slot, ID3D11SamplerState* sampler)
   {
      ID3D11SamplerState*& bound = slots[size_t(stage)][slot];
      if (bound == sampler)
         return;
      if (is_deferred)
      {
         bound = sampler;
         if (sampler)
            Hold(sampler);
         return;
      }
      if (sampler)
         sampler->AddRef();
      if (ID3D11SamplerState* previous = std::exchange(bound, sampler))
         previous->Release();
   }

   void Clear()
   {
      for (auto& stage_slots : slots)
      {
         for (ID3D11SamplerState*& slot : stage_slots)
         {
            ID3D11SamplerState* previous = std::exchange(slot, nullptr);
            if (previous && !is_deferred)
               previous->Release();
         }
      }
      recent = {};
      held.clear();
   }

private:
   static constexpr size_t MAX_HELD = 256;

   void Hold(ID3D11SamplerState* sampler)
   {
      ID3D11SamplerState*& last = recent[size_t(Hooks::Lifetime::HashObject(sampler) >> 60)];
      if (last == sampler)
         return;
      last = sampler;
      held.emplace_back(sampler);
      if (held.size() < MAX_HELD)
         return;
      // Only the bound ones
      std::vector<ComPtr<ID3D11SamplerState>> kept;
      for (const auto& stage_slots : slots)
      {
         for (ID3D11SamplerState* slot : stage_slots)
         {
            if (slot && std::ranges::find(kept, slot, &ComPtr<ID3D11SamplerState>::Get) == kept.end())
               kept.emplace_back(slot);
         }
      }
      recent = {};
      held = std::move(kept);
   }

   // The immediate context has a reference in each slot. A deferred one holds a sampler once until its commands are finished: the
   // threads that record would fight over the count of the samplers they share.
   std::array<std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT>, Shaders::D3D11_STAGE_COUNT> slots = {};
   std::array<ID3D11SamplerState*, 16> recent = {}; // Of the held ones
   std::vector<ComPtr<ID3D11SamplerState>> held;
   const bool is_deferred;
};

BoundSamplers* GetBoundSamplers(ID3D11DeviceContext* context)
{
   return Hooks::Lifetime::GetStateCached<BoundSamplers>(context);
}

std::shared_mutex sampler_map_mutex;
std::unordered_map<ID3D11SamplerState*, SamplerState*> sampler_map;
std::atomic<uint64_t> sampler_map_version = 1; // Changes with it and with its samplers' mirrors, under the lock

// In the device's private data: its tracked samplers, for the present after its offset changed. Its samplers hold the device, so
// it outlives them.
struct Registry
{
   // Lock order: before a sampler's
   std::mutex mutex;
   std::vector<SamplerState*> samplers;
   // Presenting thread
   uint32_t refreshed_generation = NO_GENERATION;
};

Registry* GetRegistry(ID3D11Device* device)
{
   return Hooks::Lifetime::GetOrCreateState<Registry>(device, [] { return new Registry(); });
}

struct SamplerState
{
   ID3D11SamplerState* sampler = nullptr; // Compared only: its final release destroys this
   ID3D11Device* device = nullptr;
   Registry* registry = nullptr;
   D3D11_SAMPLER_DESC desc = {};
   // The mirror for the offset of `generation`, null when the sampler isn't upgraded. Under sampler_map_mutex.
   ID3D11SamplerState* current = nullptr;
   std::mutex mutex; // Before sampler_map_mutex
   uint32_t generation = NO_GENERATION;
   // Every mirror made, by offset: they keep `current` alive
   std::vector<std::pair<float, ComPtr<ID3D11SamplerState>>> mirrors;

   SamplerState(ID3D11SamplerState* sampler, ID3D11Device* device, Registry* registry, const D3D11_SAMPLER_DESC& desc)
       : sampler(sampler), device(device), registry(registry), desc(desc)
   {
      {
         std::scoped_lock lock(registry->mutex);
         registry->samplers.push_back(this);
      }
      std::unique_lock lock(sampler_map_mutex);
      sampler_map[sampler] = this;
      sampler_map_version.fetch_add(1, std::memory_order_release);
   }

   ~SamplerState()
   {
      {
         std::unique_lock lock(sampler_map_mutex);
         if (const auto it = sampler_map.find(sampler); it != sampler_map.end() && it->second == this)
         {
            sampler_map.erase(it);
            sampler_map_version.fetch_add(1, std::memory_order_release);
         }
      }
      std::scoped_lock lock(registry->mutex);
      std::erase(registry->samplers, this);
   }
};

// Null for one that isn't tracked or upgraded. The pointer is only compared: wrappers may bind a sampler they released.
ID3D11SamplerState* FindMirror(ID3D11SamplerState* sampler)
{
   thread_local LookupCache<ID3D11SamplerState*, 64> cache;
   const uint64_t key = reinterpret_cast<uintptr_t>(sampler);
   if (ID3D11SamplerState* const* known = cache.Find(key, sampler_map_version))
      return *known;
   std::shared_lock lock(sampler_map_mutex);
   const auto it = sampler_map.find(sampler);
   return cache.Keep(key, sampler_map_version, it != sampler_map.end() ? it->second->current : nullptr);
}

void Refresh(SamplerState& state, uint32_t generation)
{
   std::scoped_lock lock(state.mutex);
   if (state.generation == generation)
      return;
   const float offset = GetLodBiasOffset(state.device);
   ID3D11SamplerState* mirror = nullptr;
   const auto found = std::ranges::find(state.mirrors, offset, &std::pair<float, ComPtr<ID3D11SamplerState>>::first);
   if (found != state.mirrors.end())
      mirror = found->second.Get();
   else if (const std::optional<D3D11_SAMPLER_DESC> mirror_desc = GetMirrorDesc(state.desc, offset))
   {
      ComPtr<ID3D11SamplerState> created;
      {
         const Hooks::Scope::Guard scope;
         [[maybe_unused]] const HRESULT hr = state.device->CreateSamplerState(&*mirror_desc, &created);
         ASSERT_ONCE(SUCCEEDED(hr));
      }
      mirror = created.Get();
      // D3D11 deduplicates samplers: a mirror that is another tracked sampler is held like any other, one that is this sampler isn't
      // (its own reference would keep it alive)
      if (mirror == state.sampler)
      {
         mirror = nullptr;
         created.Reset();
      }
      state.mirrors.emplace_back(offset, std::move(created));
   }
   else
      state.mirrors.emplace_back(offset, nullptr);
   state.generation = generation;
   std::unique_lock map_lock(sampler_map_mutex);
   if (std::exchange(state.current, mirror) != mirror)
      sampler_map_version.fetch_add(1, std::memory_order_release);
}
} // namespace

void TrackSampler(ID3D11Device* device, const D3D11_SAMPLER_DESC& desc, ID3D11SamplerState* sampler)
{
   // D3D11 gives the same object for the same desc: tracked once
   if (!sampler || Hooks::Lifetime::GetState<SamplerState>(sampler))
      return;
   Registry* registry = GetRegistry(device);
   if (!registry)
      return;
   if (SamplerState* state = Hooks::Lifetime::GetOrCreateState<SamplerState>(sampler, [&] { return new SamplerState(sampler, device, registry, desc); }))
      Refresh(*state, GetGeneration(device));
}

void RefreshMirrors(ID3D11Device* device)
{
   Registry* registry = Hooks::Lifetime::GetState<Registry>(device);
   if (!registry)
      return;
   const uint32_t generation = GetGeneration(device);
   if (std::exchange(registry->refreshed_generation, generation) == generation)
      return;
   std::scoped_lock lock(registry->mutex);
   for (SamplerState* state : registry->samplers)
      Refresh(*state, generation);
}

void SwapSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   if (!samplers || count == 0)
      return;
   const UINT capped = std::min<UINT>(count, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT);
   std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> swapped = {};
   bool any_swapped = false;
   for (UINT i = 0; i < capped; i++)
   {
      swapped[i] = samplers[i] ? FindMirror(samplers[i]) : nullptr;
      any_swapped |= swapped[i] != nullptr;
   }
   BoundSamplers* bound = nullptr;
   if (context && size_t(stage) < Shaders::D3D11_STAGE_COUNT)
   {
      bound = GetBoundSamplers(context);
      if (!bound && any_swapped)
         bound = Hooks::Lifetime::GetOrCreateState<BoundSamplers>(context, [context] { return new BoundSamplers(context); });
   }
   for (UINT i = 0; i < capped; i++)
   {
      if (bound && start + i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT)
         bound->Set(stage, start + i, swapped[i] ? samplers[i] : nullptr);
      if (swapped[i])
         samplers[i] = swapped[i];
   }
}

void ForgetSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count)
{
   if (BoundSamplers* bound = GetBoundSamplers(context))
      for (UINT i = 0; i < count; ++i)
         bound->Set(stage, start + i, nullptr);
}

void ReadSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   if (!samplers || start >= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT || count > D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - start)
      return;
   const BoundSamplers* bound = GetBoundSamplers(context);
   if (!bound)
      return;
   // D3D11 deduplicates samplers. Different originals can share a mirror, so use the binding slot.
   for (UINT i = 0; i < count; ++i)
   {
      ID3D11SamplerState* game = bound->Get(stage, start + i);
      if (game && samplers[i] && game != samplers[i])
      {
         game->AddRef();
         samplers[i]->Release();
         samplers[i] = game;
      }
   }
}

void ForgetContextState(ID3D11DeviceContext* context)
{
   if (BoundSamplers* bound = context ? GetBoundSamplers(context) : nullptr)
      bound->Clear();
}
} // namespace D3D11
} // namespace Samplers
} // namespace Resources
} // namespace Luma
