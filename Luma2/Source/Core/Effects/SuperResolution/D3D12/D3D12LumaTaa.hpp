#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>

#include <d3d12.h>
#include <wrl/client.h>

#include "Effects/SuperResolution/LumaTaa.hpp"
#include "Effects/SuperResolution/SuperResolutionFallback.hpp"

namespace Luma::Shaders {
struct CompiledShader;
} // namespace Luma::Shaders

namespace Luma::Effects::SR::D3D12::LumaTaa {
// At the output resolution, kept while SharesResources. The textures are in NON_PIXEL_SHADER_RESOURCE between draws.
struct Resources
{
   std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> history; // Linear color, alpha the accumulated weight
   std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> locks;
   std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, SR::LumaTaa::SAMPLE_TEXTURES> samples; // With HasRepeatCheck
   Microsoft::WRL::ComPtr<ID3D12Resource> resurrection; // With HasResurrection, a buffer: it needs no transitions
};

// Of a shader, made by a job. The job holds it and all that it needs: meanwhile the state can go, or take another.
struct Pipeline
{
   std::shared_ptr<const Shaders::CompiledShader> shader;
   Microsoft::WRL::ComPtr<ID3D12PipelineState> object; // Once `finished`: null if the device refused it
   std::atomic<bool> finished = false;
};

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   SR::LumaTaa::History history;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   Microsoft::WRL::ComPtr<ID3D12RootSignature> root_signature;
   Resources resources;
   std::unordered_map<uint64_t, std::shared_ptr<Pipeline>> pipelines; // Those asked for, by GetShaderHash
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, ID3D12Device* device);
void Deinit(State& state);
// At the present, for the draws after it: starts making the pipeline, which takes a driver up to half a second
void PreparePipeline(State& state, const SettingsData& settings);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D12GraphicsCommandList* command_list, const SettingsData& settings);
bool Evaluate(State& state, ID3D12GraphicsCommandList* command_list, const DrawInputs<ID3D12Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D12GraphicsCommandList, ID3D12Resource>);
} // namespace Luma::Effects::SR::D3D12::LumaTaa
