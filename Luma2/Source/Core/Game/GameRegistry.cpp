#include "Game/GameRegistry.hpp"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "Effects/Bloom/BloomModule.hpp"
#include "Effects/SMAA/SmaaModule.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayComposition.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/Swapchain.hpp"
#include "Draw/DrawModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
#include "Effects/SuperResolution/Vulkan/VulkanSRBridge.hpp"
#endif
#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/TextureLoader.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "System/Modules.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Game {
namespace {
struct Declarations
{
   Info info;
   Events events;
   D3D11::Events d3d11_events;
   D3D12::Events d3d12_events;
   Vulkan::Events vulkan_events;
   GameDeviceDataType device_data;
   ApiSet supported_apis = {Api::D3D11, Api::D3D12};
   bool options_set = false;
   std::unordered_map<uint32_t, D3D11::DrawCallback> draw_callbacks;
   std::unordered_map<uint32_t, D3D12::DrawCallback> d3d12_draw_callbacks;
   std::unordered_map<uint32_t, Vulkan::DrawCallback> vulkan_draw_callbacks;
};

Declarations declarations;

template <typename Functions, typename Callback, typename Function>
void Request(Functions& functions, Callback callback, std::initializer_list<Function> required)
{
   if (!callback)
      return;
   for (const Function function : required)
      functions.set(size_t(function));
}

template <typename ShaderDraw, typename Callback>
void IndexShaderDraws(const std::vector<ShaderDraw>& shader_draws, std::unordered_map<uint32_t, Callback>& callbacks, Api api)
{
   callbacks.clear();
   for (const ShaderDraw& shader_draw : shader_draws)
   {
      for (const uint32_t hash : shader_draw.hashes)
      {
         if (!callbacks.insert_or_assign(hash, shader_draw.callback).second)
            Log::Warning("Game: a second {} draw callback for 0x{:08X} replaces the first", GetName(api), hash);
      }
   }
}
} // namespace

void SetInfo(const Info& info)
{
   declarations.info = info;
#ifdef LUMA_PROJECT_NAME
   if (declarations.info.name.empty())
      declarations.info.name = LUMA_PROJECT_NAME;
#endif
}

void SetEvents(const Events& events)
{
   declarations.events = events;
}

void SetEvents(const D3D11::Events& events)
{
   declarations.d3d11_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.draw_callbacks, Api::D3D11);
}

void SetEvents(const D3D12::Events& events)
{
   declarations.d3d12_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.d3d12_draw_callbacks, Api::D3D12);
}

void SetEvents(const Vulkan::Events& events)
{
   declarations.vulkan_events = events;
   IndexShaderDraws(events.on_shader_draw, declarations.vulkan_draw_callbacks, Api::Vulkan);
}

void SetOptions(const Options& options)
{
   if (declarations.options_set)
   {
      ASSERT_ONCE_MSG(false, "Game::SetOptions is called once, in Init");
      Log::Error("Game: a second SetOptions is ignored, the first one's options stay");
      return;
   }
   declarations.options_set = true;
   Resources::LumaCBuffers::SetOptions(options.cbuffers);
   Effects::Bloom::SetEnabled(options.bloom);
   Effects::SMAA::SetEnabled(options.smaa);
   Effects::XeGTAO::SetEnabled(options.xegtao);
   auto bindings = options.bindings;
   bindings.static_samplers |= options.smaa || options.bloom;
   bindings.track_compute |= options.xegtao;
   Resources::Bindings::SetOptions(bindings);
   Resources::Textures::SetOptions(options.textures);
   Shaders::Patching::SetOptions(options.patching);
   Resources::Samplers::SetOptions(options.samplers);
   Resources::Chains::SetOptions(options.chains);
   Resources::Scaling::SetOptions(options.scaling);
   Resources::Pool::SetOptions(options.resource_pool);
   Draw::SetOptions(options.draw);
   Display::Swapchain::SetOptions(options.swapchain);
   // Before the saved settings load, so asserts in the rest of Init follow the game's choice
   Notifications::SetSilentAsserts(options.notifications.silent_asserts);
   Luma::Settings::SetDefault(Luma::Settings::Core::SILENT_ASSERTS, options.notifications.silent_asserts);
   Display::Composition::SetOptions(options.composition);
   Effects::SR::SetOptions(options.sr);
   Effects::FG::SetOptions(options.fg);
   Effects::LowLatency::SetOptions(options.low_latency);
   Compatibility::SetOptions(options.compatibility);
   declarations.device_data = options.device_data;
   Hooks::Vulkan::SetRequirementOptions({.upscalers = options.vulkan.upscalers || options.sr.enable || options.fg.enable,
      .low_latency = options.low_latency.enable,
      .frame_generation = options.fg.enable,
      .dxvk_sets = options.vulkan.dxvk_sets});
   declarations.supported_apis = options.supported_apis;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (options.sr.enable && options.supported_apis.Has(Api::Vulkan) && !System::Modules::IsWine())
   {
      Tracking::Vulkan::Splits::SetEnabled(true);
      Effects::SR::Vulkan::SRBridge::RegisterShaders();
   }
#endif
}

namespace Registry {
const Info& GetInfo()
{
   return declarations.info;
}

const Events& GetEvents()
{
   return declarations.events;
}

const D3D11::Events& GetD3D11Events()
{
   return declarations.d3d11_events;
}

const D3D12::Events& GetD3D12Events()
{
   return declarations.d3d12_events;
}

const Vulkan::Events& GetVulkanEvents()
{
   return declarations.vulkan_events;
}

ApiSet GetSupportedApis()
{
   return declarations.supported_apis;
}

bool HasSupportedApi(ApiSet apis)
{
   if (const std::shared_ptr<Shaders::Store> shown = Shaders::GetShownStore())
      return apis.Has(shown->api);
   return declarations.supported_apis.Intersects(apis);
}

D3D11::DrawCallback FindDrawCallback(uint32_t hash)
{
   const auto it = declarations.draw_callbacks.find(hash);
   return it != declarations.draw_callbacks.end() ? it->second : nullptr;
}

bool HasDrawCallbacks()
{
   const D3D11::Events& events = declarations.d3d11_events;
   return !declarations.draw_callbacks.empty() || events.on_draw_or_dispatch || events.on_variant_draw;
}

D3D12::DrawCallback FindD3D12DrawCallback(uint32_t hash)
{
   const auto it = declarations.d3d12_draw_callbacks.find(hash);
   return it != declarations.d3d12_draw_callbacks.end() ? it->second : nullptr;
}

bool HasD3D12DrawCallbacks()
{
   const D3D12::Events& events = declarations.d3d12_events;
   return !declarations.d3d12_draw_callbacks.empty() || events.on_draw_or_dispatch || events.on_variant_draw;
}

Vulkan::DrawCallback FindVulkanDrawCallback(uint32_t hash)
{
   auto it = declarations.vulkan_draw_callbacks.find(hash);
   if (it == declarations.vulkan_draw_callbacks.end() && !declarations.vulkan_draw_callbacks.empty())
   {
      if (const uint32_t key_hash = Shaders::DxvkBindings::GetKeyHash(hash))
         it = declarations.vulkan_draw_callbacks.find(key_hash);
   }
   return it != declarations.vulkan_draw_callbacks.end() ? it->second : nullptr;
}

bool HasVulkanDrawCallbacks()
{
   const Vulkan::Events& events = declarations.vulkan_events;
   // Luma's passes can run in these too: they need to know what the game bound
   const bool records_elsewhere = events.on_copy || events.on_end_pass || events.on_begin_command_buffer || events.on_end_command_buffer;
   return !declarations.vulkan_draw_callbacks.empty() || HasVulkanCallbacksForEveryDraw() || events.on_draw_while_off || records_elsewhere ||
      Effects::MotionVectors::Vulkan::IsConfigured();
}

bool HasVulkanCallbacksForEveryDraw()
{
   const Vulkan::Events& events = declarations.vulkan_events;
   return events.on_draw_or_dispatch || events.on_variant_draw;
}

Hooks::D3D12::Functions GetRequestedD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (Resources::Bindings::GetOptions().track_compute)
      functions.set(size_t(SetRootArguments));
   if (HasD3D12DrawCallbacks())
   {
      // The calls, and the binds that tell which pipeline they run
      for (const Hooks::D3D12::Function function : {Reset, ClearState, SetPipelineState, Draw, Dispatch, ExecuteIndirect, ExecuteBundle})
         functions.set(size_t(function));
   }
   const D3D12::Events& events = declarations.d3d12_events;
   Request(functions, events.on_map, {ResourcePool});
   Request(functions, events.on_unmap, {ResourcePool});
   Request(functions, events.on_copy, {Copy});
   Request(functions, events.on_resource_barrier, {ResourceBarrier});
   Request(functions, events.on_set_root_cbv, {SetRootArguments});
   Request(functions, events.on_set_root_srv, {SetRootArguments});
   Request(functions, events.on_set_root_uav, {SetRootArguments});
   Request(functions, events.on_set_root_constants, {SetRootArguments});
   Request(functions, events.on_set_root_descriptor_table, {SetRootArguments});
   Request(functions, events.on_set_vertex_buffers, {SetVertexBuffers});
   Request(functions, events.on_clear_render_target_view, {Clear});
   return functions;
}

Hooks::DXGI::Functions GetRequestedDXGIFunctions()
{
   using enum Hooks::DXGI::Function;
   const Events& events = declarations.events;
   // Core hooks every DXGI function at startup, so these requests only record what the events need.
   Hooks::DXGI::Functions functions;
   Request(functions, events.on_create_swapchain, {ResizeBuffers});
   Request(functions, events.on_init_swapchain, {ResizeBuffers});
   Request(functions, events.on_present, {Present});
   Request(functions, events.on_post_present, {Present});
   Request(functions, declarations.d3d12_events.on_present, {Present});
   return functions;
}

Hooks::D3D11::Functions GetRequestedFunctions()
{
   using enum Hooks::D3D11::Function;
   const D3D11::Events& d3d11 = declarations.d3d11_events;
   Hooks::D3D11::Functions functions;
   Request(functions, d3d11.on_create_shader,
      {CreateVertexShader, CreateHullShader, CreateDomainShader, CreateGeometryShader, CreateGeometryShaderWithStreamOutput, CreatePixelShader, CreateComputeShader});
   Request(functions, d3d11.on_create_buffer, {CreateBuffer});
   Request(functions, d3d11.on_init_buffer, {CreateBuffer});
   Request(functions, d3d11.on_create_texture_2d, {CreateTexture2D});
   Request(functions, d3d11.on_init_texture_2d, {CreateTexture2D});
   Request(functions, d3d11.on_resource_destroyed, {CreateBuffer, CreateTexture1D, CreateTexture2D, CreateTexture3D, OpenSharedResource});
   Request(functions, d3d11.on_init_shader_resource_view, {CreateShaderResourceView});
   Request(functions, d3d11.on_init_render_target_view, {CreateRenderTargetView});
   Request(functions, d3d11.on_init_unordered_access_view, {CreateUnorderedAccessView});
   Request(functions, d3d11.on_init_depth_stencil_view, {CreateDepthStencilView});
   Request(functions, d3d11.on_view_destroyed, {CreateShaderResourceView, CreateRenderTargetView, CreateUnorderedAccessView, CreateDepthStencilView});
   Request(functions, d3d11.on_create_sampler_state, {CreateSamplerState});
   Request(functions, d3d11.on_create_blend_state, {CreateBlendState});
   Request(functions, d3d11.on_init_input_layout, {CreateInputLayout});
   Request(functions, d3d11.on_input_layout_destroyed, {CreateInputLayout});
   Request(functions, d3d11.on_bind_render_targets, {OMSetRenderTargets});
   Request(functions, d3d11.on_bind_render_targets_and_unordered_access_views, {OMSetRenderTargetsAndUnorderedAccessViews});
   Request(functions, d3d11.on_bind_constant_buffers,
      {VSSetConstantBuffers, HSSetConstantBuffers, DSSetConstantBuffers, GSSetConstantBuffers, PSSetConstantBuffers, CSSetConstantBuffers});
   Request(functions, d3d11.on_bind_viewports, {RSSetViewports});
   Request(functions, d3d11.on_bind_scissor_rects, {RSSetScissorRects});
   Request(functions, d3d11.on_bind_blend_state, {OMSetBlendState});
   Request(functions, d3d11.on_bind_depth_stencil_state, {OMSetDepthStencilState});
   Request(functions, d3d11.on_bind_vertex_buffers, {IASetVertexBuffers});
   Request(functions, d3d11.on_bind_index_buffer, {IASetIndexBuffer});
   Request(functions, d3d11.on_clear_state, {ClearState});
   Request(functions, d3d11.on_map, {Map});
   Request(functions, d3d11.on_unmap, {Unmap});
   Request(functions, d3d11.on_unmapped, {Unmap});
   Request(functions, d3d11.on_update_subresource, {UpdateSubresource});
   Request(functions, d3d11.on_copy_resource, {CopyResource});
   Request(functions, d3d11.on_copy_subresource_region, {CopySubresourceRegion});
   Request(functions, d3d11.on_copy_structure_count, {CopyStructureCount});
   Request(functions, d3d11.on_resolve_subresource, {ResolveSubresource});
   Request(functions, d3d11.on_clear_render_target_view, {ClearRenderTargetView});
   Request(functions, d3d11.on_clear_view, {ClearView});
   Request(functions, d3d11.on_init_deferred_context, {CreateDeferredContext});
   Request(functions, d3d11.on_deferred_context_destroyed, {CreateDeferredContext});
   Request(functions, d3d11.on_finish_command_list, {FinishCommandList});
   Request(functions, d3d11.on_execute_command_list, {ExecuteCommandList});
   Request(functions, HasDrawCallbacks(),
      {Draw, DrawInstanced, DrawIndexed, DrawIndexedInstanced, DrawAuto, DrawInstancedIndirect, DrawIndexedInstancedIndirect, Dispatch, DispatchIndirect});
   Request(functions, d3d11.on_draw_while_off,
      {Draw, DrawInstanced, DrawIndexed, DrawIndexedInstanced, DrawAuto, DrawInstancedIndirect, DrawIndexedInstancedIndirect});
   return functions;
}

Hooks::Vulkan::Functions GetRequestedVulkanFunctions()
{
   using enum Hooks::Vulkan::Function;
   Hooks::Vulkan::Functions functions;
   const Vulkan::Events& events = declarations.vulkan_events;
   // The shaders of a pipeline and the entries of an update template are only known from their creation
   const bool needs_objects = events.on_create_graphics_pipeline || events.on_init_graphics_pipeline || events.on_init_compute_pipeline || events.on_push_descriptors;
   if (HasVulkanDrawCallbacks() || needs_objects || Resources::Database::Vulkan::IsNeeded() || Resources::Samplers::IsNeeded() || Resources::Chains::NeedsVulkanCalls() ||
      Resources::Scaling::IsNeeded() || Resources::Bindings::GetOptions().read_buffers || Resources::Bindings::GetOptions().track_uploads || Tracking::Vulkan::Splits::IsEnabled())
   {
      // The calls, and all that tells what they run and read. Few of the copies are hooked (Hooks::Vulkan::LookupFeatureDetour).
      for (const Hooks::Vulkan::Function function : {ShaderModule, Pipeline, Resource, Memory, Descriptor, RenderPass, CommandBuffer, State, Draw, Dispatch, Copy})
         functions.set(size_t(function));
   }
   return functions;
}

// The groups of the functions its command events hook, one by one (Hooks::Vulkan::LookupFeatureDetour)
Hooks::Vulkan::Functions GetVulkanEventFunctions()
{
   using enum Hooks::Vulkan::Function;
   Hooks::Vulkan::Functions functions;
#define LUMA_EVENT_FUNCTION(group, name) functions[size_t(group)] = functions[size_t(group)] || CommandEvents::Vulkan::CommandEvent<&Hooks::Vulkan::DeviceFunctions::name>::IsNeeded();
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_EVENT_FUNCTION)
#undef LUMA_EVENT_FUNCTION
   return functions;
}

void LogDeclarations()
{
   const Info& info = declarations.info;
   const ApiSet apis = declarations.supported_apis;
   std::string used;
   for (const Api api : ALL_APIS)
   {
      if (apis.Has(api))
         used += std::format("{}{}", used.empty() ? "" : ", ", GetName(api));
   }
   Log::Info("Game: {} {} uses {}. Its events need {} DXGI, {} D3D11, {} D3D12 and {} Vulkan functions, with draw callbacks for {} D3D11, {} D3D12 and {} Vulkan shaders",
      info.name.empty() ? "(unnamed game)" : info.name, info.version, used.empty() ? "no API" : used, GetRequestedDXGIFunctions().count(),
      GetRequestedFunctions().count(), GetRequestedD3D12Functions().count(), (GetRequestedVulkanFunctions() | GetVulkanEventFunctions()).count(), declarations.draw_callbacks.size(), declarations.d3d12_draw_callbacks.size(),
      declarations.vulkan_draw_callbacks.size());
}

void Reset()
{
   declarations = {};
   Resources::LumaCBuffers::SetOptions({});
   Effects::Bloom::SetEnabled(false);
   Effects::SMAA::SetEnabled(false);
   Effects::XeGTAO::SetEnabled(false);
   Resources::Bindings::SetOptions({});
   Resources::Textures::SetOptions({});
   Shaders::Patching::SetOptions({});
   Resources::Samplers::SetOptions({});
   Resources::Chains::SetOptions({});
   Resources::Scaling::SetOptions({});
   Resources::Upgrade::SetRules({});
   Effects::LowLatency::SetOptions({});
   Effects::MotionVectors::Vulkan::Reset();
   Tracking::Vulkan::Splits::SetEnabled(false);
   Display::Swapchain::SetOptions({});
   Display::Composition::SetOptions({});
   Draw::SetOptions({});
}

void CreateDeviceData(Device device)
{
   if (!declarations.device_data.create)
      return;
   if (DeviceData* data = Devices::Find(device))
      data->game = declarations.device_data.create();
}

void DestroyDeviceData(Device device)
{
   if (DeviceData* data = Devices::Find(device); data && data->game)
   {
      if (declarations.device_data.destroy)
         declarations.device_data.destroy(data->game);
      data->game = nullptr;
   }
}
} // namespace Registry
} // namespace Game
} // namespace Luma
