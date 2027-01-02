#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "Effects/SuperResolution/SuperResolutionFallback.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"

struct NVSDK_NGX_Handle;
struct NVSDK_NGX_Parameter;

namespace Luma {
namespace Effects {
namespace SR {
namespace D3D12 {
namespace Dlss {
// The features that no list and no queue uses anymore. Their last reference goes on any thread, also under a queue's lock, where NGX can't be called:
// it's only put down here.
struct Retired
{
   struct Feature
   {
      NVSDK_NGX_Handle* handle = nullptr;
      NVSDK_NGX_Parameter* params = nullptr;
   };

   std::mutex mutex; // None is taken under it
   std::vector<Feature> features;
   uint32_t held = 0; // Features that aren't here yet
};

struct State
{
   Capabilities capabilities;
   bool frees_memory = false; // NGX keeps the memory of a released feature for the next one otherwise: half a GB in 4K
   SettingsData settings;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   NVSDK_NGX_Parameter* capabilities_params = nullptr;
   NVSDK_NGX_Parameter* runtime_params = nullptr;
   NVSDK_NGX_Handle* feature = nullptr;
   Hooks::Lifetime::D3D12::RetainedObject feature_lifetime;
   std::shared_ptr<Retired> retired = std::make_shared<Retired>(); // Also the features' holders'
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, ID3D12Device* device);
void Deinit(State& state);
void ReleaseResources(State& state);
// Under the lock of the draws. How many features are still held by the state, lists or queues.
uint32_t ReleaseRetired(State& state);
bool UpdateSettings(State& state, ID3D12GraphicsCommandList* command_list, const SettingsData& settings);
bool Evaluate(State& state, ID3D12GraphicsCommandList* command_list, const DrawInputs<ID3D12Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D12GraphicsCommandList, ID3D12Resource>);
} // namespace Dlss
} // namespace D3D12
} // namespace SR
} // namespace Effects
} // namespace Luma
