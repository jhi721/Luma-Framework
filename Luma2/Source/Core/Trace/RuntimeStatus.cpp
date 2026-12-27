#include "Trace/RuntimeStatus.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>

#include <Windows.h>

#include <format>
#include <set>

#include "Common/Api.hpp"
#include "Compatibility/ReShade/ReShade.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12PipelineLibrary.hpp"
#include "Shaders/D3D12/D3D12RootSignatures.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Shaders/ShaderInvariants.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/User32/User32DisplayHooks.hpp"
#include "Trace/Performance.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/ThirdPartyModules.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderStore.hpp"
#include "System/JobQueue.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Log/LogFile.hpp"
#include "System/Vulkan/VulkanAdapter.hpp"
#include "System/Modules.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Utils/Format.hpp"
#include "Utils/Strings.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#include "Validation/Validation.hpp"

namespace Luma {
namespace Trace {
namespace {
// Older than this, the game isn't presenting (minimized, paused, a loading screen, a debugger)
constexpr uint64_t PRESENTING_MS = 1000;

std::atomic<uint64_t> last_present_ms = 0;
std::atomic<uint64_t> frame_count = 0;

struct RegisteredPropertyProvider
{
   std::string name;
   PropertyProvider provider = nullptr;
};

// Never held with another lock
std::mutex mutex;
std::vector<SwapchainInfo> swapchains;
std::vector<RegisteredPropertyProvider> property_providers;

bool HasD3D12Device()
{
   return std::ranges::any_of(Shaders::GetStores(), [](const std::shared_ptr<Shaders::Store>& store) { return store->api == Api::D3D12; });
}

// DXGI's names for the ones it has too
std::string GetColorSpaceName(VkColorSpaceKHR color_space)
{
   switch (color_space)
   {
   case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: return std::string(Display::Swapchain::DXGI::GetName(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
   case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return std::string(Display::Swapchain::DXGI::GetName(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
   case VK_COLOR_SPACE_HDR10_ST2084_EXT: return std::string(Display::Swapchain::DXGI::GetName(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
   default: return std::format("VkColorSpaceKHR {}", uint32_t(color_space));
   }
}
} // namespace

void SetSwapchain(SwapchainInfo info)
{
   std::scoped_lock lock(mutex);
   const auto it = std::ranges::find_if(swapchains, [&](const SwapchainInfo& known) { return known.id == info.id && known.device == info.device; });
   if (it != swapchains.end())
      *it = std::move(info);
   else
      swapchains.push_back(std::move(info));
}

void RemoveSwapchain(uint64_t id, uint64_t device)
{
   std::scoped_lock lock(mutex);
   std::erase_if(swapchains, [&](const SwapchainInfo& info) { return info.id == id && info.device == device; });
}

void RemoveSwapchains(uint64_t device)
{
   std::scoped_lock lock(mutex);
   std::erase_if(swapchains, [device](const SwapchainInfo& info) { return info.device == device; });
}

void RegisterPropertyProvider(std::string_view group_name, PropertyProvider provider)
{
   if (group_name.empty())
      return;
   std::scoped_lock lock(mutex);
   for (RegisteredPropertyProvider& entry : property_providers)
   {
      if (entry.name == group_name)
      {
         entry.provider = provider;
         return;
      }
   }
   if (provider)
      property_providers.push_back({std::string(group_name), provider});
}

void RecordPresent()
{
   if constexpr (!ENABLED)
      return;
   last_present_ms.store(GetTickCount64(), std::memory_order_relaxed);
   frame_count.fetch_add(1, std::memory_order_relaxed);
}

OverlaySummary GetOverlaySummary()
{
   OverlaySummary summary;
   {
      std::scoped_lock lock(mutex);
      if (!swapchains.empty())
         summary.primary_swapchain = swapchains.front();
   }
   const Hooks::Counts hooks = Hooks::GetCounts();
   summary.hooks_installed = hooks.installed;
   summary.hooks_failed = hooks.failed;
   const Shaders::Patching::Status patches = Shaders::Patching::GetStatus(Shaders::GetShownStore().get());
   summary.broken_recipes = patches.broken_recipes;
   summary.failed_patches = patches.failed;
   const Validation::Counts validation = Validation::GetCounts();
   summary.validation_errors = validation.errors;
   summary.validation_corruptions = validation.corruptions;
   return summary;
}

FgInfo GetFrameGenerationInfo()
{
   const Effects::FG::RuntimeInfo info = Effects::FG::GetRuntimeInfo();
   return {
      .enabled = info.enabled,
      .deferred_to_native_fg = info.deferred_to_native_fg,
      .using_d3d12_proxy = info.using_d3d12_proxy,
      .active_type = info.active_provider ? std::string(Effects::FG::GetTypeName(*info.active_provider)) : "None",
      .unavailable_reason = info.unavailable_reason,
      .version = info.capabilities.version,
      .active_low_latency = info.active_low_latency ? std::string(Effects::FG::GetLowLatencyName(*info.active_low_latency)) : "None",
      .generating = info.generating,
      .output_supported = info.output_supported,
      .has_depth = info.has_depth,
      .has_motion_vectors = info.has_motion_vectors,
      .has_hudless = info.has_hudless,
      .has_ui = info.has_ui,
      .requested_multiplier = info.requested_multiplier,
      .max_multiplier = info.capabilities.max_generated_frames + 1,
      .fps_limit = info.fps_limit,
      .presented_frames = info.presented_frames,
      .sdk_presented_frames = info.sdk_presented_frames,
      .sdk_status = info.sdk_status,
      .frames_captured = info.frames_captured,
   };
}

Status GetStatus(bool overlay_open)
{
   Status status;
   const Game::Info& info = Game::Registry::GetInfo();
   status.game = std::string(info.name);
   status.version = std::string(info.version);
   status.pid = GetCurrentProcessId();
   status.bits = uint32_t(sizeof(void*) * 8);
   status.exe_path = Utils::Strings::ToUtf8(System::Modules::GetPath(nullptr));
   status.luma_path = Utils::Strings::ToUtf8(System::Modules::GetSelfDirectory());
   status.log_path = Utils::Strings::ToUtf8(Log::GetPath());
   if (const uint64_t last_present = last_present_ms.load(std::memory_order_relaxed))
   {
      status.ms_since_present = int64_t(GetTickCount64() - last_present);
      status.presenting = uint64_t(status.ms_since_present) < PRESENTING_MS;
   }
   status.frame_count = frame_count.load(std::memory_order_relaxed);
   {
      std::scoped_lock lock(mutex);
      status.swapchains = swapchains;
   }
   if (!status.swapchains.empty())
      status.api = status.swapchains.front().api;

   status.overlay_open = overlay_open;
   const Hooks::Counts hooks = Hooks::GetCounts();
   status.counts = {Hooks::DeviceProxy::GetCount() + Hooks::GetVulkanDeviceCount(), uint32_t(status.swapchains.size()), hooks.declared, hooks.installed,
      hooks.failed};
   const Hooks::Verification verification = Hooks::GetLastVerification();
   const Hooks::PresentChain present = Hooks::GetPresentChain();
   constexpr std::string_view PRESENT_ORDERS[] = {"not hooked", "alone", "luma outermost", "overlay outermost"};
   status.hooks = {.intact = verification.intact,
      .chained = verification.chained,
      .restored = verification.restored,
      .detoured_before = verification.detoured_before,
      .neutralised = hooks.neutralised,
      .overlays = Hooks::ThirdPartyModules::GetLoaded(),
      .present_order = std::string(PRESENT_ORDERS[size_t(present.order)]),
      .present_overlay = present.overlay};
   status.reshade = {Compatibility::ReShade::DescribeLoadState(), Compatibility::ReShade::DescribeBridge(), Compatibility::ReShade::DescribeMirrorSwapchainView()};

   for (const Api api : ALL_APIS)
   {
      if (Game::Registry::GetSupportedApis().Has(api))
         status.supported_apis.emplace_back(GetName(api));
   }
   const std::shared_ptr<Shaders::Store> shown = Shaders::GetShownStore();
   for (const std::shared_ptr<Shaders::Store>& store : Shaders::GetStores())
   {
      const Shaders::BuildInfo build = Shaders::GetLastBuild(*store);
      status.devices.push_back({.api = std::string(GetName(store->api)),
         .shown = store == shown,
         .shaders = {.build = build.id,
            .compiled = build.compiled,
            .cached = build.cached,
            .failed = build.failed,
            .patched = Shaders::Patching::GetStatus(store.get()).patched}});
   }
   status.shaders.loaded = Shaders::Variants::IsLoaded();
   if (shown)
   {
      for (const Shaders::Database::Shader* shader : Shaders::Database::GetShaders())
         status.shaders.replaced += shader->objects && Shaders::Variants::HasVariant(*shown, shader->hash);
   }
   status.shaders.has_compilation_errors = Shaders::GetLastBuild().failed != 0;
   const Shaders::Patching::Status patching = Shaders::Patching::GetStatus(Shaders::GetShownStore().get());
   status.patches = {.needed = patching.needed,
      .loaded = patching.loaded,
      .running = patching.running,
      .recipes = patching.recipes,
      .patched = patching.patched,
      .unmatched = patching.unmatched,
      .failed = patching.failed,
      .pending = patching.pending,
      .broken_recipes = patching.broken_recipes};
   const Resources::Mirrors::Stats mirrors = Resources::Mirrors::GetStats();
   const Resources::Chains::Stats chains = Resources::Chains::GetStats();
   const Resources::Scaling::Stats scaling = Resources::Scaling::GetStats();
   status.resources = {
      .upgrades = Resources::Mirrors::IsNeeded(),
      .samplers = Resources::Samplers::IsNeeded(),
      .method = Resources::Mirrors::UsesInPlace() ? "InPlace" : "Mirror",
      .mirrors = mirrors.mirrors,
      .mirror_mb = mirrors.bytes >> 20,
      .views = mirrors.views,
      .in_place = mirrors.in_place,
      .in_place_saved_mb = mirrors.in_place_saved_bytes >> 20,
      .in_place_resized = mirrors.in_place_resized,
      .lod_bias_offset = Resources::Samplers::GetShownLodBiasOffset(),
      .chains = {
         .mode = std::string(Resources::Chains::GetModeName(chains.mode)),
         .seeds = chains.seeds,
         .direct_propagations = chains.direct_propagations,
         .indirect_propagations = chains.indirect_propagations,
         .deferred_queued = chains.deferred_queued,
      },
      .scaling = {
         .mode = std::string(Resources::Scaling::GetModeName(scaling.mode)),
         .active = scaling.active,
         .activating_thread = scaling.activating_thread,
         .scaled_mirrors = scaling.scaled_mirrors,
         .pool_size = scaling.pool_size,
         .invalidations = scaling.invalidations,
         .viewport_rescales = scaling.viewport_rescales,
         .scissor_rescales = scaling.scissor_rescales,
         .copy_box_rescales = scaling.copy_box_rescales,
         .clear_rect_rescales = scaling.clear_rect_rescales,
         .scaled_blits = scaling.scaled_blits,
         .cross_thread_overlaps = scaling.cross_thread_overlaps,
         .waiting = Resources::Upgrade::Vulkan::GetStats().waiting_images,
      },
   };
   const Effects::SR::RuntimeInfo sr_info = Effects::SR::GetRuntimeInfo();
   status.sr = {
      .enabled = sr_info.enabled,
      .active_type = std::string(Effects::SR::GetTypeName(sr_info.active_provider)),
      .refusal = Effects::SR::GetRefusal(sr_info),
      .drew_this_frame = sr_info.drew_this_frame,
      .render_width = sr_info.last_draw.render_width ? sr_info.last_draw.render_width : sr_info.settings.render_width,
      .render_height = sr_info.last_draw.render_height ? sr_info.last_draw.render_height : sr_info.settings.render_height,
      .output_width = sr_info.settings.output_width,
      .output_height = sr_info.settings.output_height,
   };
   for (size_t i = 0; i < Effects::SR::TYPE_COUNT; i++)
   {
      if (sr_info.backends[i].supported)
         status.sr.supported_backends.emplace_back(Effects::SR::GetTypeName(Effects::SR::Type(i)));
   }
   status.fg = GetFrameGenerationInfo();
   if (Effects::LowLatency::IsNeeded())
   {
      const Effects::LowLatency::RuntimeInfo low_latency = Effects::LowLatency::GetRuntimeInfo();
      status.low_latency = {
         .mode = int32_t(Effects::LowLatency::GetMode()),
         .activity = std::string(Effects::LowLatency::GetActivityName(low_latency.activity)),
         .latency_ms = low_latency.latency_ms,
         .sleep_ms = low_latency.sleep_ms,
      };
   }
   const Performance::FramePacing pacing = Performance::GetFramePacing();
   status.frame_pacing = {.native_fps = pacing.native_fps, .output_fps = pacing.output_fps, .frame_time_ms = pacing.frame_time_ms};
   const Compatibility::Status mw = Compatibility::GetStatus();
   status.middleware = {
      .ngx_hooked = mw.ngx_hooked,
      .streamline_hooked = mw.streamline_hooked,
      .ffx_hooked = mw.ffx_hooked,
      .xess_hooked = mw.xess_hooked,
      .xess_fg_hooked = mw.xess_fg_hooked,
      .native_fg_active = mw.native_fg_active,
      .native_fg_provider = mw.native_fg_provider,
      .sr_calls = mw.sr_calls,
      .fg_calls = mw.fg_calls,
      .mirrored_resources = mw.mirrored_resources,
      .hdr_overrides = mw.hdr_overrides,
   };
   if (const std::optional<Display::Swapchain::Vulkan::Status> presented = Display::Swapchain::Vulkan::GetStatus())
   {
      const Display::Swapchain::Vulkan::SwapchainInfo& real = presented->swapchain;
      status.output = OutputInfo{
         .mode = std::string(Display::Swapchain::GetName(presented->mirror ? Display::Swapchain::Mode::Mirror : Display::Swapchain::Mode::Native)),
         .output_mode = std::string(Display::Swapchain::GetName(presented->output)),
         .color_space = GetColorSpaceName(real.color_space),
         .game_color_space = GetColorSpaceName(presented->game_color_space),
         .game_format = uint32_t(Utils::Format::Vulkan::ToDXGI(presented->game_format)),
         .real_format = uint32_t(Utils::Format::Vulkan::ToDXGI(real.format)),
         .game_width = presented->game_size.width,
         .game_height = presented->game_size.height,
         .real_width = real.width,
         .real_height = real.height,
         .game_buffers = real.image_count, // The mirror has as many
         .real_buffers = real.image_count,
         .tearing = real.present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR || real.present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR, // As created
         .borderless = Display::Swapchain::IsBorderless(),
         .game_fullscreen = real.exclusive_replaced || Hooks::DisplaySettings::User32::IsModeKept(),
         .composed = presented->composed,
         .hdr_supported = presented->display.hdr_supported,
         .hdr_enabled = presented->display.hdr_enabled,
         .peak_nits = presented->display.peak_nits,
         .sdr_white_nits = presented->display.sdr_white_nits,
      };
   }
   else if (const Display::Swapchain::DXGI::Status output = Display::Swapchain::DXGI::GetStatus(); output.known)
   {
      status.output = OutputInfo{
         .mode = output.mode,
         .output_mode = output.output_mode,
         .color_space = std::string(Display::Swapchain::DXGI::GetName(output.color_space)),
         .game_color_space = output.game_color_space ? std::string(Display::Swapchain::DXGI::GetName(*output.game_color_space)) : std::string(),
         .game_format = uint32_t(output.game_format),
         .real_format = uint32_t(output.real_format),
         .game_width = output.game_width,
         .game_height = output.game_height,
         .real_width = output.real_width,
         .real_height = output.real_height,
         .game_buffers = output.game_buffers,
         .real_buffers = output.real_buffers,
         .flip_model = output.flip_model,
         .tearing = output.tearing,
         .borderless = output.borderless,
         .game_fullscreen = output.game_fullscreen,
         .composed = output.composed,
         .wrapped = output.wrapped,
         .hdr_supported = output.hdr_supported,
         .hdr_enabled = output.hdr_enabled,
         .peak_nits = output.peak_nits,
         .sdr_white_nits = output.sdr_white_nits,
      };
   }
   if (status.output)
   {
      // Written on the presenting thread: a torn read only mixes two frames' values
      const CB::LumaGlobalSettings& settings = Resources::LumaCBuffers::cb_luma_global_settings;
      status.output->display_mode = settings.DisplayMode;
      status.output->peak_white_nits = settings.PeakWhiteNits;
      status.output->game_paper_white_nits = settings.GamePaperWhiteNits;
      status.output->ui_paper_white_nits = settings.UIPaperWhiteNits;
      status.output->wants_hdr10_plus = System::Display::WantsHdr10PlusGaming();
   }
   const System::Jobs::Status jobs = System::Jobs::GetStatus();
   status.shaders.job = jobs.name;
   status.jobs = {jobs.threads, jobs.running, jobs.queued};

   if (HasD3D12Device())
   {
      D3D12Info& d3d12 = status.d3d12.emplace();
      const Shaders::Database::D3D12::Stats database = Shaders::Database::D3D12::GetStats();
      d3d12.pipelines = database.pipelines;
      d3d12.mesh_pipelines = database.mesh_pipelines;
      d3d12.state_objects = database.state_objects;
      const Shaders::Compiler::DxcStatus dxc = Shaders::Compiler::GetDxcStatus();
      d3d12.dxc_loaded = dxc.loaded;
      d3d12.dxil_signer_loaded = dxc.signer_loaded;
      for (const Shaders::Database::Shader* shader : Shaders::Database::GetShaders())
      {
         if (Shaders::Compiler::IsDxilTarget(shader->target))
            d3d12.dxil_shaders++;
      }
      d3d12.extended_root_signatures = database.extended_signatures;
      d3d12.unextended_root_signatures = database.unextended_signatures;
      d3d12.largest_extended_root_signature_dwords = database.largest_extended_dwords;
      d3d12.luma_root_signature_dwords = Shaders::RootSignatures::D3D12::LUMA_DWORDS;
      d3d12.unextended_root_signature_dwords = database.unextended_dwords;
#if DEVELOPMENT || TEST
      d3d12.rejected_variants = Shaders::Invariants::GetRejectedCount();
#endif
      const Shaders::Variants::D3D12::Stats variants = Shaders::Variants::D3D12::GetStats();
      d3d12.variant_pipelines = {variants.pipelines, variants.ready, variants.pending, variants.failed};
      const Shaders::PipelineLibrary::D3D12::Stats library = Shaders::PipelineLibrary::D3D12::GetStats();
      d3d12.luma_pipeline_library = {library.hits, library.misses, library.stored, library.format_sets};
      const Resources::Database::D3D12::Stats resources = Resources::Database::D3D12::GetStats();
      d3d12.cbuffer_ring_bytes = resources.ring_bytes;
      d3d12.luma_textures = resources.textures;
      d3d12.texture_tables = resources.tables;
      d3d12.view_tables = resources.view_tables;
      const Resources::HeapTail::D3D12::Stats tails = Resources::HeapTail::D3D12::GetStats();
      d3d12.heap_tails = tails.heaps;
      d3d12.heaps_without_tail = tails.refused;
      d3d12.heap_tails_without_ring = tails.fixed_only;
      d3d12.heap_tails_over_tier_2 = tails.over_tier_2;
      d3d12.heaps_over_tier_2_refused = tails.over_tier_2_refused;
      d3d12.heap_ring_blocks = tails.ring_blocks;
      d3d12.heap_ring_full = tails.ring_full;
      const Resources::Mirrors::D3D12::Counters mirrored = Resources::Mirrors::D3D12::GetCounters();
      d3d12.mirrors = {mirrored.descriptors, mirrored.samplers, mirrored.swapped_copies, mirrored.direct_writes, variants.format_variants,
         variants.warmed_format_variants, mirrored.converted_copies, mirrored.unhandled_copies, mirrored.uav_clears, mirrored.unhandled_clears,
         mirrored.aliasing_barriers, mirrored.in_place_converted_copies, mirrored.in_place_unhandled_copies, mirrored.in_place_unasked_placed,
         mirrored.in_place_unfit_placed};
      status.unimplemented.enhanced_barrier_resources = mirrored.layout_resources;
      status.unimplemented.reserved_resources = mirrored.reserved_resources;
      status.unimplemented.anisotropic_static_samplers = Shaders::RootSignatures::D3D12::GetAnisotropicStaticSamplerSignatures();
      status.unimplemented.pipelines_without_desc = variants.draws_without_desc;
      d3d12.register_model = std::format("space{}", Resources::Bindings::GetOptions().d3d12_space);
#if DEVELOPMENT
      const Resources::Descriptors::D3D12::Stats descriptors = Resources::Descriptors::D3D12::GetStats();
      d3d12.descriptor_heaps = descriptors.heaps;
      d3d12.resources = descriptors.resources;
      std::set<uint32_t> spaces;
      for (const Shaders::Database::Shader* shader : Shaders::Database::GetShaders())
      {
         const Shaders::Container::Bindings& bindings = shader->bindings;
         for (const Shaders::Container::Binding& binding : bindings.bindings)
            spaces.insert(binding.space);
         d3d12.heap_indexed_shaders += bindings.resource_heap_indexed || bindings.sampler_heap_indexed;
         d3d12.unbounded_array_shaders += Shaders::Container::HasUnbounded(bindings);
      }
      d3d12.game_register_spaces.assign(spaces.begin(), spaces.end());
#endif
   }
   for (const std::shared_ptr<Hooks::Vulkan::DeviceDispatch>& device : Hooks::Vulkan::GetDevices())
   {
      VulkanInfo& vulkan = status.vulkan ? *status.vulkan : status.vulkan.emplace();
      if (const std::optional<System::DXGI::VideoMemoryInfo> memory = System::Vulkan::QueryVideoMemory(device->device))
         vulkan.video_memory = {memory->dedicated_mb, memory->budget_mb, memory->current_usage_mb};
      for (const Resources::Database::Vulkan::ManagedTexture& texture : Resources::Database::Vulkan::GetTextures(*device))
      {
         const VkExtent3D& extent = texture.image.extent;
         vulkan.luma_textures.push_back({std::string(texture.name), std::string(Utils::Format::GetName(Utils::Format::Vulkan::ToDXGI(texture.image.format))),
            {extent.width, extent.height, extent.depth}, texture.image.range.levelCount, texture.bytes >> 10, texture.tagged, texture.reference, texture.loaded});
      }
      if (const std::shared_ptr<const Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(device->physical_device); instance && instance->is_dxvk)
         vulkan.dxvk_sets = Hooks::Vulkan::BindsDxvkThroughSets(Game::Registry::HasVulkanDrawCallbacks(), Game::Registry::GetVulkanEventFunctions());
      if (device->objects->uploads)
      {
         using Uploads = Tracking::Vulkan::Uploads;
         const Uploads::Counts counts = device->objects->uploads->GetCounts();
         vulkan.constant_reads = {.from_copies = counts.reads[size_t(Uploads::Source::Copy)],
            .from_mapped = counts.reads[size_t(Uploads::Source::Mapped)],
            .failed = counts.reads[size_t(Uploads::Source::None)],
            .copies = counts.writes,
            .most_copies = counts.most_writes,
            .overflows = counts.overflows};
      }
      vulkan.luma_pipelines += Draw::Vulkan::GetPipelineCount(*device);
      const Shaders::Variants::Vulkan::Stats variants = Shaders::Variants::Vulkan::GetStats(*device);
      vulkan.variant_pipelines.tracked += variants.pipelines;
      vulkan.variant_pipelines.ready += variants.ready;
      vulkan.variant_pipelines.pending += variants.pending;
      vulkan.variant_pipelines.failed += variants.failed;
      vulkan.format_variants += variants.format_variants;
      const Resources::Samplers::Vulkan::Stats samplers = Resources::Samplers::Vulkan::GetStats(*device);
      vulkan.upgraded_samplers += samplers.samplers;
      vulkan.replaced_sets += samplers.sets;
   }
   if (status.vulkan)
   {
      if (Shaders::DxvkBindings::ConstantErrors errors = Shaders::DxvkBindings::GetConstantErrors(); !errors.last.empty())
         status.vulkan->dxvk_constant_errors = {errors.shaders, errors.failed_reads, std::move(errors.last)};
#if DEVELOPMENT
      const Stats::Vulkan::MemoryStats memory = Stats::Vulkan::GetMemoryStats();
      GameMemoryInfo& game_memory = status.vulkan->game_memory.emplace();
      for (size_t i = 0; i < memory.calls.size(); i++)
      {
         const Stats::Vulkan::MemoryCallStats& call = memory.calls[i];
         game_memory.calls[std::string(Stats::Vulkan::MEMORY_CALL_NAMES[i])] = {call.count, call.last_second, call.ms, call.worst_ms};
      }
      game_memory.frames = memory.frames;
      game_memory.slow_frames = memory.slow_frames;
      game_memory.worst_frame_ms = memory.worst_frame_ms;
      game_memory.allocated_mb = memory.allocated_bytes >> 20;
      game_memory.largest_allocation_kb = memory.largest_allocation >> 10;
      game_memory.reusable_allocations = memory.reusable;
      game_memory.reusable_ms = memory.reusable_ms;
#endif
      const Resources::HeapTail::Vulkan::Stats tails = Resources::HeapTail::Vulkan::GetStats();
      status.vulkan->heap_tails = tails.heaps;
      status.vulkan->heaps_without_tail = tails.without_tail;
      status.vulkan->heap_tail_blocks = tails.blocks;
      status.vulkan->heap_tail_refusals = tails.refusals;
      status.vulkan->heap_tail_error = tails.error;
   }
   status.unimplemented.stream_output_variants = Shaders::Variants::D3D11::GetStreamOutputVariants();
   status.unimplemented.resolves_between_formats = Resources::Mirrors::D3D11::GetUnhandledResolves();
   if (Game::Registry::HasSupportedApi({Api::Vulkan}))
   {
      const Resources::Upgrade::Vulkan::Stats upgrades = Resources::Upgrade::Vulkan::GetStats();
      status.resources.vulkan = {upgrades.images, upgrades.refused_images, upgrades.passes, upgrades.converted_copies, upgrades.unhandled_copies, upgrades.skipped_secondaries, upgrades.stale_secondaries,
         upgrades.patched_shaders, upgrades.shader_outputs};
      const Resources::Upgrade::Vulkan::Live::Stats live = Resources::Upgrade::Vulkan::Live::GetStats();
      status.resources.vulkan->live = {live.switched, live.bytes >> 20, live.behind, live.switches, live.copies};
      const auto get_name = [](VkFormat format) { return std::string(Utils::Format::GetName(Utils::Format::Vulkan::ToDXGI(format))); };
      for (const Resources::Upgrade::Vulkan::Live::Info& image : Resources::Upgrade::Vulkan::Live::GetInfos())
      {
         status.resources.vulkan->live.images.push_back({image.game, image.current, get_name(image.game_format), get_name(image.format), {image.game_size.width, image.game_size.height},
            {image.size.width, image.size.height}, image.reason});
      }
   }
   {
      const Resources::Pool::Stats pool = Resources::Pool::GetStats();
      status.resource_pool = {pool.enabled, pool.active, pool.upload_hits, pool.upload_misses, pool.readback_hits, pool.readback_misses,
         pool.default_hits, pool.default_misses, pool.texture_hits, pool.texture_misses, pool.pooled_buffers, pool.pooled_bytes >> 20,
         pool.retiring_buffers, pool.deferred_queued, pool.deferred_drained, pool.worst_drain_ms};
   }
   {
      const Resources::Allocator::Stats allocator = Resources::Allocator::GetStats();
      status.resource_allocator = {allocator.textures, allocator.bytes >> 20, allocator.transient_textures, allocator.transient_bytes >> 20, allocator.created,
         allocator.transient_hits, allocator.transient_misses};
      for (const Resources::Allocator::TextureInfo& texture : Resources::Allocator::GetTextures())
         status.resource_allocator.list.push_back({texture.name, std::string(GetName(texture.api)), std::string(Utils::Format::GetName(texture.format)),
            {texture.width, texture.height, texture.depth}, texture.bytes >> 10});
   }

   const Validation::Counts validation = Validation::GetCounts();
   status.validation = {Validation::IsDebugLayerOn(), Validation::IsGpuValidationOn(), validation.corruptions, validation.errors, validation.warnings};

   MEMORYSTATUSEX memory = {sizeof(MEMORYSTATUSEX)};
   if (GlobalMemoryStatusEx(&memory))
   {
      status.virtual_used_mb = (memory.ullTotalVirtual - memory.ullAvailVirtual) >> 20;
      status.virtual_total_mb = memory.ullTotalVirtual >> 20;
      status.system_memory_load_percent = memory.dwMemoryLoad;
   }
   std::vector<RegisteredPropertyProvider> providers_copy;
   {
      std::scoped_lock lock(mutex);
      providers_copy = property_providers;
   }
   for (const RegisteredPropertyProvider& entry : providers_copy)
   {
      if (!entry.provider)
         continue;
      std::vector<PropertyEntry> entries = entry.provider();
      if (!entries.empty())
         status.properties.push_back({entry.name, std::move(entries)});
   }
   return status;
}

std::string DescribeRootSignatures()
{
   if (!HasD3D12Device())
      return {};
   const Shaders::Database::D3D12::Stats database = Shaders::Database::D3D12::GetStats();
   std::string text = std::format("D3D12 root signatures: {} extended (largest {} DWORDs, and Luma's {} at most), {} not", database.extended_signatures,
      database.largest_extended_dwords, Shaders::RootSignatures::D3D12::LUMA_DWORDS, database.unextended_signatures);
   for (size_t i = 0; i < database.unextended_dwords.size(); i++)
      text += std::format("{}{}", i == 0 ? " (DWORDs: " : ", ", database.unextended_dwords[i]);
   if (!database.unextended_dwords.empty())
      text += ")";
#if DEVELOPMENT || TEST
   if (const uint32_t rejected = Shaders::Invariants::GetRejectedCount())
      text += std::format("; {} variant{} refused by D3D12's invariants", rejected, rejected == 1 ? "" : "s");
#endif
   const Shaders::Compiler::DxcStatus dxc = Shaders::Compiler::GetDxcStatus();
   text += std::format("; DXC: {} (dxil.dll: {})", dxc.loaded ? "loaded" : "missing", dxc.signer_loaded ? "loaded" : "missing");
   return text;
}
} // namespace Trace
} // namespace Luma
