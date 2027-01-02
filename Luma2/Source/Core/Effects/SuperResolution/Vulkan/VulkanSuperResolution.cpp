#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Draw/Draw.hpp"
#include "Effects/SuperResolution/SRBridgeProviders.hpp"
#include "Effects/SuperResolution/SRBridgeSession.hpp"
#include "Effects/SuperResolution/SuperResolutionProviders.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanDlss.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFfxFsr.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanLumaTaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSRBridge.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanXeSS.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#endif

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
namespace {
namespace Database = Resources::Database;
namespace Allocator = Resources::Allocator::Vulkan;
using Database::Vulkan::Image;
using Hooks::Vulkan::DeviceDispatch;

using LumaTaaProvider = Providers::Provider<Type::LumaTaa, LumaTaa::State, &LumaTaa::Init>;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
template <Type type>
using HelperProvider = Providers::Provider<type, SRBridge::State, [](SRBridge::State& state, VkDevice) { return SRBridge::Init(state, type); }>;
using Backends = Providers::Set<HelperProvider<Type::Dlss>, HelperProvider<Type::Fsr4>, HelperProvider<Type::Fsr3>, HelperProvider<Type::XeSS>, LumaTaaProvider>;
#else
using DlssProvider = Providers::Provider<Type::Dlss, Dlss::State, &Dlss::Init>;
using XeSSProvider = Providers::Provider<Type::XeSS, XeSS::State, &XeSS::Init>;
using Fsr4Provider = Providers::Provider<Type::Fsr4, FfxFsr::State, [](FfxFsr::State& state, VkDevice device) { return FfxFsr::Init(state, device, true); }>;
using Fsr3Provider = Providers::Provider<Type::Fsr3, FfxFsr::State, [](FfxFsr::State& state, VkDevice device) { return FfxFsr::Init(state, device, false); }>;
using Backends = Providers::Set<DlssProvider, Fsr4Provider, Fsr3Provider, XeSSProvider, LumaTaaProvider>;
#endif
using SR::Bridge::IS_BRIDGED;

constexpr size_t INPUT_COUNT = INPUT_BINDINGS<Image>.size(), GUIDE_COUNT = GUIDE_BINDINGS<Image>.size();
// The draw's inputs, then Ray Reconstruction's guides, which only its draws have
constexpr auto BINDINGS = [] {
   std::array<InputBinding<Image>, INPUT_COUNT + GUIDE_COUNT> bindings = {};
   std::ranges::copy(GUIDE_BINDINGS<Image>, std::ranges::copy(INPUT_BINDINGS<Image>, bindings.begin()).out);
   return bindings;
}();
constexpr size_t OUTPUT = std::ranges::find(BINDINGS, InputUsage::Output, &InputBinding<Image>::usage) - BINDINGS.begin();
constexpr size_t COLOR = std::ranges::find(BINDINGS, Database::Sr::COLOR, &InputBinding<Image>::key) - BINDINGS.begin();
using Images = std::array<Image, BINDINGS.size()>;
using ImageLayouts = std::array<VkImageLayout, BINDINGS.size()>;

// Of the output's stand-in: whatever the game's is, a pass converts to it
constexpr VkFormat STAND_IN_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;

// What Ray Reconstruction can refuse a draw for
struct GuidedRequest
{
   Request draw;
   std::array<Request::Input, GUIDE_COUNT> guides;

   bool operator==(const GuidedRequest&) const = default;
};

// What it can't draw is plain DLSS's: `Fallback` doesn't hear of it
struct GuidedDraws
{
   Refusals<GuidedRequest> refusals;
   // At the last present
   Selection selection;
   Math::uint2 output, render;
   std::vector<std::string> reported; // Already logged
};
} // namespace

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   const std::shared_ptr<SRBridge::Session> session = SRBridge::CreateSession();
   // `initialized` is for the providers of the helper, which can restart
   bool own_initialized = false;
   uint32_t helper_unused_frames = 0;
#endif
   Backends backends;
   Record record;
   // Written in place of an output that the providers can't write, or that is also an input
   std::shared_ptr<const Allocator::Image> stand_in;
   uint32_t stand_in_idle_frames = 0; // Since a draw used it
   Fallback<Request> fallback{"Vulkan"};
   GuidedDraws guided;
};

namespace {
std::shared_ptr<DeviceState> FindState(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   return dispatch ? dispatch->upscalers : nullptr;
}

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
// What the helper said since the last call
void TakeOutcomes(DeviceState& state, const DeviceDispatch& dispatch)
{
   const auto refuse = [&](const SRBridge::Outcome& outcome, Refusal refusal) {
      if (const std::optional<Refusal> left = GetRefusal(dispatch, std::move(refusal)))
         state.fallback.Refuse(state.record, outcome.type, *outcome.request, *left, std::chrono::steady_clock::now());
   };
   for (SRBridge::Outcome& outcome : SRBridge::TakeOutcomes(*state.session))
   {
      if (!outcome.replied)
      {
         state.record.force_reset |= outcome.type == state.record.active_provider; // The history misses a frame
         if (outcome.gave_up)
         {
            refuse(outcome, {std::string(SR::Bridge::GAVE_UP)});
         }
         continue;
      }
      Providers::Visit(state.backends, outcome.type, [&]<typename ProviderT>(ProviderT& provider) {
         if constexpr (IS_BRIDGED<ProviderT>)
         {
            provider.state.phases = outcome.phases;
            provider.state.capabilities.supported = outcome.supported;
         }
         return true;
      });
      state.record.capabilities[size_t(outcome.type)].supported = outcome.supported;
      if (outcome.drew)
         state.fallback.Accept(outcome.type, *outcome.request);
      else
         refuse(outcome, {SR::Bridge::GetFailure(outcome.request->settings), true});
   }
}
#endif

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
// As the helper is now, for the next choice of a provider
void MarkPrepared(DeviceState& state)
{
   Providers::ForEach(state.backends, [&]<typename ProviderT>(const ProviderT& provider) {
      if constexpr (IS_BRIDGED<ProviderT>)
      {
         Capabilities& capabilities = state.record.capabilities[size_t(provider.type)];
         capabilities.prepared = SRBridge::IsPrepared(*state.session, provider.type);
         capabilities.preparing = SRBridge::IsPreparing(*state.session, provider.type);
      }
   });
}
#endif

void EnsureInitialized(DeviceState& state, const DeviceDispatch& dispatch)
{
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   // The helper may never start, and end at any time: until it's back, the providers left are the ones on the game's device
   const bool is_first = !std::exchange(state.own_initialized, true);
   const bool is_known = SRBridge::Connect(*state.session, dispatch) || SRBridge::IsRefused(*state.session);
   TakeOutcomes(state, dispatch);
   if (!is_first && is_known == state.initialized)
      return;
   state.initialized = is_known;
   const Type last = state.record.active_provider;
   Providers::ForEach(state.backends, [&]<typename ProviderT>(ProviderT& provider) {
      if constexpr (IS_BRIDGED<ProviderT>)
      {
         provider.state.session = state.session;
         if (is_known)
            Providers::Init(provider, dispatch.device);
         else
            Deinit(provider.state);
      }
      else if (is_first)
         Providers::Init(provider, dispatch.device);
      state.record.capabilities[size_t(provider.type)] = provider.state.capabilities;
   });
   MarkPrepared(state);
   ChooseActiveProvider(state.record);
   state.record.force_reset |= state.record.active_provider != last;
#else
   if (std::exchange(state.initialized, true))
      return;
   Providers::ForEach(state.backends, [&](auto& provider) {
      Providers::Init(provider, dispatch.device);
      state.record.capabilities[size_t(provider.type)] = provider.state.capabilities;
      if constexpr (requires { provider.state.ray_reconstruction; })
         state.record.ray_reconstruction = provider.state.ray_reconstruction;
   });
   ChooseActiveProvider(state.record);
#endif
}

// The images for a draw, with the views the providers need
struct Bound
{
   Images images;
   Image output; // The entry's, when `images` has its stand-in
   bool dispatches_copy = false; // From there: storage images take a dispatch, which every queue has
};

struct BindError
{
   Refusal refusal;
   bool is_provider = false; // Another one can take the images
};

// The first mip and layer of each: what the providers read or write
std::expected<Bound, BindError> Bind(DeviceState& state, Type type, const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& recorded, Images images, const Request& request, bool ignores_alpha)
{
   const Math::uint2 output_size = {request.settings.output_width, request.settings.output_height};
   const auto refuse = [](std::string reason, bool is_provider = false, bool can_heal = false) { return std::unexpected(BindError{{std::move(reason), can_heal}, is_provider}); };
   Resources::Vulkan::CommandArena* const arena = Database::Vulkan::GetArena(dispatch, recorded);
   if (!arena)
      return refuse("the device is gone");
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
      if (!IsRead(type, BINDINGS[i].key))
         images[i] = {};
      images[i].range.levelCount = images[i].range.layerCount = 1;
      if (images[i] && images[i].layout == VK_IMAGE_LAYOUT_UNDEFINED)
         return refuse(std::format("the layout of the game's image for \"{}\" isn't known", Database::GetName(BINDINGS[i].key)));
   }
   Bound bound = {.images = std::move(images)};
   Image& target = bound.images[OUTPUT];
   const std::string_view target_name = Database::GetName(BINDINGS[OUTPUT].key);
   const VkExtent3D target_size = target.GetSize();
   if (target_size.width < output_size.x || target_size.height < output_size.y)
      return refuse(std::format("\"{}\" is {}x{}, smaller than the output's {}x{}", target_name, target_size.width, target_size.height, output_size.x, output_size.y));
   const bool is_input = std::ranges::count(bound.images, target.image, &Image::image) > 1;
   const bool is_storage = (target.usage & VK_IMAGE_USAGE_STORAGE_BIT) && !Utils::Format::Vulkan::IsSrgb(target.format); // No sRGB format is written by shaders
   const bool can_clear = type != Type::Dlss || (target.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT); // As NGX may
   const bool writes_alpha = type != Type::Fsr4 || ignores_alpha; // Its shaders leave it to the driver, NaN too: the copy writes 1, as the others do
   const bool is_whole = type != Type::Fsr3 || request.inputs[OUTPUT].mips_and_layers == Math::uint2{1, 1}; // AMD's library takes no part of an image
   if (is_input || !is_storage || !can_clear || !writes_alpha || !is_whole)
   {
      const bool is_provider = !is_input && is_storage;
      bound.dispatches_copy = is_storage && dispatch.creation.HasStorageWithoutFormat();
      if (!bound.dispatches_copy && !(target.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
         return refuse(std::format("\"{}\" is neither a storage image nor a color target", target_name), is_provider);
      if (!bound.dispatches_copy && !request.has_graphics)
         return refuse(std::format("\"{}\" can only be written by a draw, which its queue doesn't have", target_name), is_provider);
      const Allocator::ImageDesc desc = {
         .name = "SR output", .format = STAND_IN_FORMAT, .extent = {output_size.x, output_size.y, 1}, .usage = VK_IMAGE_USAGE_STORAGE_BIT};
      if (!state.stand_in || !Allocator::Fits(state.stand_in->GetDesc(), desc))
         state.stand_in = Allocator::Create(Database::Vulkan::GetOwner(dispatch), desc);
      if (!state.stand_in)
         return refuse("the output's stand-in couldn't be made", is_provider, true);
      state.stand_in_idle_frames = 0;
      bound.output = std::exchange(target,
         Image{.image = state.stand_in->GetHandle(),
            .format = desc.format,
            .extent = desc.extent,
            .range = state.stand_in->GetRange(),
            .usage = desc.usage | VK_IMAGE_USAGE_SAMPLED_BIT,
            .object = state.stand_in,
            .opaque = !writes_alpha});
   }
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
      Image& image = bound.images[i];
      if (!image)
         continue;
      using Shaders::Spirv::Descriptor;
      const std::expected<VkImageView, std::string> view = Database::Vulkan::GetView(*arena, image,
         {.name = std::string(Database::GetName(BINDINGS[i].key)),
            .kind = i == OUTPUT ? Descriptor::Kind::StorageImage : Descriptor::Kind::SampledImage,
            .dimension = Descriptor::Dimension::_2D});
      if (!view)
         return refuse(std::format("an image can't be used: {}", view.error()));
      image.view = *view;
      Database::Vulkan::Reference(recorded.handle, image.object);
   }
   return bound;
}

Request::Input DescribeInput(const DeviceDispatch& dispatch, const Image& image)
{
   const VkExtent3D size = image.GetSize();
   return {.format = image.format,
      .type = image.type,
      .samples = image.samples,
      .usage = image.usage,
      .size = {size.width, size.height},
      .mips_and_layers = GetMipsAndLayers(dispatch, image),
      .has_layout = image.layout != VK_IMAGE_LAYOUT_UNDEFINED};
}

Request GetRequest(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& recorded, const Images& images, const DrawOverrides& overrides)
{
   const DeviceData* const data = Devices::Find(dispatch.device);
   Request request = {.settings = BuildSettingsData(GetOptions(), data ? data->GetResolutions() : Devices::DefaultResolutions(), overrides),
      .has_graphics = !std::ranges::contains(dispatch.creation.compute_families, recorded.queue_family),
      .can_leave_pass = Tracking::Vulkan::GetPassError(recorded, VK_PIPELINE_BIND_POINT_COMPUTE).empty()};
   for (size_t i = 0; i < INPUT_COUNT; i++)
   {
      if (images[i])
         request.inputs[i] = DescribeInput(dispatch, images[i]);
   }
   return request;
}

// Once each
void ReportGuided(DeviceState& state, std::string message)
{
   if (std::ranges::contains(state.guided.reported, message))
      return;
   Log::Warning("Vulkan: {}", message);
   state.guided.reported.push_back(std::move(message));
}

void ReportPlainDraw(DeviceState& state, Record& record, std::string reason)
{
   ReportGuided(state, std::format("DLSS draws without Ray Reconstruction, {}", reason));
   record.ray_reconstruction.missing = std::move(reason);
}

void RefuseGuided(DeviceState& state, Record& record, const DeviceDispatch& dispatch, const GuidedRequest& request, std::optional<Refusal> refusal)
{
   refusal = GetRefusal(dispatch, std::move(refusal));
   if (!refusal)
      return;
   state.guided.refusals.Refuse(request, *refusal, std::chrono::steady_clock::now(), false);
   ReportPlainDraw(state, record, std::move(refusal->reason));
}

struct Guided
{
   Images images; // The draw's, with the guides
   GuidedRequest request;
};

// For a draw that Ray Reconstruction makes: this frame's guides. None for plain DLSS.
std::optional<Guided> FindGuides(DeviceState& state, Record& record, const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& recorded, const Images& images, const Request& request,
   const Prepared& prepared)
{
   // As the game saw it when it chose its passes
   if (record.active_provider != Type::Dlss || !record.ray_reconstruction.active || prepared.settings.dynamic_resolution)
      return std::nullopt;
   const auto miss = [&](std::string reason) {
      ReportPlainDraw(state, record, std::move(reason));
      return std::nullopt;
   };
   if (!prepared.params.has_matrices)
      return miss("the game gave no matrices of its camera");
   Guided guided = {.images = images, .request = {.draw = request}};
   for (size_t i = 0; i < GUIDE_COUNT; i++)
   {
      const auto& [key, field, usage] = GUIDE_BINDINGS<Image>[i];
      const bool is_optional = usage == InputUsage::Optional;
      // Not Luma's texture of an earlier frame
      const bool is_tagged = Database::FindResource(dispatch.device, key).tagged;
      if (!is_tagged && is_optional)
         continue;
      Image image = is_tagged ? Database::Vulkan::FindResource(dispatch, recorded, key) : Image();
      const VkExtent3D size = image.GetSize();
      std::string reason;
      if (!image)
         reason = std::format("the game gave no \"{}\" for the frame", Database::GetName(key));
      else if (image.layout == VK_IMAGE_LAYOUT_UNDEFINED)
         reason = std::format("the layout of the game's image for \"{}\" isn't known", Database::GetName(key));
      else if (size.width < prepared.params.render_width || size.height < prepared.params.render_height)
         reason = std::format("\"{}\" is {}x{}, smaller than the render size's {}x{}", Database::GetName(key), size.width, size.height, prepared.params.render_width, prepared.params.render_height);
      else if (key == Database::Sr::COLOR_BEFORE_TRANSPARENCY && image.format != images[COLOR].format)
         reason = std::format("\"{}\" hasn't the color's format", Database::GetName(key));
      if (!reason.empty() && !is_optional)
         return miss(std::move(reason));
      if (!reason.empty())
      {
         ReportGuided(state, std::format("DLSS Ray Reconstruction draws without a guide, {}", reason));
         continue;
      }
      guided.request.guides[i] = DescribeInput(dispatch, image);
      guided.images[INPUT_COUNT + i] = std::move(image);
   }
   if (!state.guided.refusals.CanAsk(guided.request, std::chrono::steady_clock::now(), false))
      return std::nullopt;
   return guided;
}

// Before the record's update: whether the game's next frame is for Ray Reconstruction again after a refusal
void UpdateGuided(GuidedDraws& guided, RayReconstruction& ray_reconstruction, const Resolutions& resolutions, const Selection& selection)
{
   if (!ray_reconstruction.supported)
      return;
   const auto now = std::chrono::steady_clock::now();
   if (std::exchange(guided.selection, selection) != selection | std::exchange(guided.output, resolutions.output) != resolutions.output |
      std::exchange(guided.render, resolutions.render) != resolutions.render)
      guided.refusals.Forget();
   guided.refusals.EndFrame(now, false);
   ray_reconstruction.refusal = guided.refusals.GetReason();
   ray_reconstruction.retry_seconds = guided.refusals.GetRetrySeconds(now);
}

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
// Has the helper prepare the provider that is wanted now. Until it can draw, Luma TAA stands in: it's the active one after this.
template <typename IsInHelper>
void UpdatePreparation(DeviceState& state, const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& recorded, const Images& images, const Request& request, const DrawOverrides& overrides, IsInHelper&& is_in_helper)
{
   Record& record = state.record;
   const auto now = std::chrono::steady_clock::now();
   const Type wanted = state.fallback.FindToPrepare(record, request, now, is_in_helper);
   if (wanted != Type::None)
      state.helper_unused_frames = 0; // A refused provider is asked again before "GetWantedType" returns it
   if (const std::optional<Prepared> draw = PrepareDraw(record, wanted, dispatch.device, overrides))
   {
      // Not for what no provider can draw: the helper would refuse it as this one's fault
      const std::expected<Bound, BindError> bound = Bind(state, wanted, dispatch, recorded, images, request, overrides.ignores_alpha);
      if (!bound && !bound.error().is_provider)
         return state.fallback.Refuse(record, Type::None, request, bound.error().refusal, now);
      const std::expected<bool, Refusal> ready =
         bound ? SRBridge::Prepare(*state.session, dispatch, wanted, draw->settings, draw->params, std::span(bound->images).first<INPUT_COUNT>()) : std::unexpected(bound.error().refusal);
      state.fallback.OnPrepared(record, wanted, request, ready, now, is_in_helper);
   }
   UpdateActiveProvider(record);
}
#endif

void Move(VkCommandBuffer command_buffer, Bound& bound, const ImageLayouts& layouts)
{
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
      Image& image = bound.images[i];
      if (!image)
         continue;
      // The game may tag one image for two inputs: it moves once
      const auto is_same = [&](const Image& other) {
         return other.image == image.image && other.range.baseMipLevel == image.range.baseMipLevel && other.range.baseArrayLayer == image.range.baseArrayLayer;
      };
      if (std::ranges::find_if(bound.images, is_same) == bound.images.begin() + i)
         Draw::Vulkan::Transition(command_buffer, image, layouts[i]);
      else
         image.layout = layouts[i];
   }
}

// With the provider that `record` has
Attempt Run(DeviceState& state, Record& record, Purpose purpose, const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& recorded, const Images& images, const Request& request,
   const DrawOverrides& overrides)
{
   const VkCommandBuffer command_buffer = recorded.handle;
   const Type type = record.active_provider;
   std::optional<Prepared> prepared = PrepareDraw(record, type, dispatch.device, overrides);
   if (!prepared)
      return {.refusal = Refusal{"the draw is too small"}, .is_provider = false};
   std::optional<Guided> guided = purpose == Purpose::Draw ? FindGuides(state, record, dispatch, recorded, images, request, *prepared) : std::nullopt;
   std::expected<Bound, BindError> bound = Bind(state, type, dispatch, recorded, guided ? guided->images : images, request, overrides.ignores_alpha);
   if (!bound && guided)
   {
      Refusal refusal = std::move(bound.error().refusal);
      bound = Bind(state, type, dispatch, recorded, images, request, overrides.ignores_alpha);
      if (bound) // Then it was a guide's
         RefuseGuided(state, record, dispatch, guided->request, std::move(refusal));
      guided.reset();
   }
   if (!bound)
      return {.refusal = std::move(bound.error().refusal), .is_provider = bound.error().is_provider};
   // The copy of a stand-in may be a draw
   const VkPipelineBindPoint bind_point = bound->output && !bound->dispatches_copy ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE;
   if (std::string error = Tracking::Vulkan::GetPassError(recorded, bind_point); !error.empty())
      return {.refusal = Refusal{std::move(error)}, .is_provider = false};
   if (!Draw::Vulkan::LeaveRenderPass(command_buffer, "Super Resolution"))
      return {.refusal = Refusal{"its commands couldn't be recorded (see Luma.log)", true}, .is_provider = false};

   DrawInputs<Image> inputs;
   ImageLayouts found, wanted;
   wanted.fill(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   wanted[OUTPUT] = VK_IMAGE_LAYOUT_GENERAL;
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
      inputs.*BINDINGS[i].field = bound->images[i] ? &bound->images[i] : nullptr;
      found[i] = bound->images[i].layout;
   }
   if (bound->output) // The stand-in stays where it is: it's written whole each time
      found[OUTPUT] = wanted[OUTPUT];
   Move(command_buffer, *bound, wanted);
   Attempt attempt;
   const auto draw = [&](auto& provider) {
      if (!UpdateSettings(provider.state, command_buffer, prepared->settings))
         return false;
      record.last_jitter_phases = GetJitterPhases(provider.state);
      return Evaluate(provider.state, command_buffer, inputs, prepared->params);
   };
   attempt.drew = Providers::Visit(state.backends, type, [&]<typename ProviderT>(ProviderT& provider) {
      provider.state.refusal.reset();
      if constexpr (IS_BRIDGED<ProviderT>)
         provider.state.request = std::make_shared<const Request>(request);
      bool drew = false;
      if (guided)
      {
         const SettingsData plain = std::exchange(prepared->settings, BuildRayReconstructionSettings(prepared->settings));
         drew = draw(provider);
         if (drew)
         {
            state.guided.refusals.Accept(guided->request);
            record.ray_reconstruction.missing.clear();
         }
         else
         {
            RefuseGuided(state, record, dispatch, guided->request, std::exchange(provider.state.refusal, std::nullopt));
            prepared->settings = plain;
            for (const auto& binding : GUIDE_BINDINGS<Image>)
               inputs.*binding.field = nullptr;
         }
      }
      if (!drew)
         drew = draw(provider);
      attempt.refusal = std::move(provider.state.refusal);
      if (purpose != Purpose::Draw && attempt.refusal)
         ReleaseResources(provider.state); // Providers::ReleaseUnselected was there before
      return drew;
   });
   Validation::Vulkan::RecordPass(command_buffer, "Super Resolution"); // For the report of a lost device
   // What the SDK wrote is there for all that follows
   Tracking::Vulkan::Synchronize(dispatch, command_buffer);
   Move(command_buffer, *bound, found);
   if (purpose == Purpose::Ask || (purpose == Purpose::Try && !attempt.drew))
      return attempt;
   if (attempt.drew && bound->output)
   {
      constexpr std::string_view NAME = "Super Resolution copy";
      const Math::uint2 size = {prepared->settings.output_width, prepared->settings.output_height};
      if (bound->dispatches_copy)
         attempt.drew = Draw::Vulkan::DispatchCompute(command_buffer,
            {.name = NAME, .shader = "Copy_CS"_h, .inputs = {.sources = {inputs.output_color, 1}}, .outputs = {bound->output}, .groups = {(size.x + 7) / 8, (size.y + 7) / 8, 1}});
      else
         attempt.drew = Draw::Vulkan::DrawFullscreen(command_buffer,
            {.name = NAME, .vertex_shader = "Copy_VS"_h, .pixel_shader = "Copy_PS"_h, .inputs = {.sources = {inputs.output_color, 1}}, .target = bound->output, .viewport_size = size});
      if (!attempt.drew && Database::HasShader(dispatch.device, bound->dispatches_copy ? "Copy_CS"_h : "Copy_PS"_h))
      {
         attempt.refusal = Refusal{"its image couldn't be copied to the output (see Luma.log)", true};
         attempt.is_provider = false;
      }
   }
   FinishDraw(record, dispatch.device, *prepared, attempt.drew);
#if DEVELOPMENT
   const Image& written = bound->output ? bound->output : *inputs.output_color;
   const std::array<const Image*, 12> sources = {inputs.source_color, inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha,
      inputs.diffuse_albedo, inputs.specular_albedo, inputs.normals_roughness, inputs.specular_hit_distance, inputs.color_before_transparency, inputs.depth_of_field};
   if (Trace::Capture::IsRecording())
      Trace::Vulkan::AddSrPass(dispatch, command_buffer, DescribeDraw(record, *prepared, attempt.drew, bool(bound->output)), sources, written);
   if (Trace::Readback::IsArmed() || Trace::DebugDraw::IsActive())
   {
      std::vector<Trace::Readback::Vulkan::PassView> views = {{Trace::Readback::ViewKind::RenderTarget, 0, &written}};
      for (uint32_t slot = 0; slot < sources.size(); slot++)
         views.push_back({Trace::Readback::ViewKind::ShaderResource, slot, sources[slot]});
      const std::string name = Trace::Vulkan::GetSrPassName(GetTypeName(type));
      Trace::Readback::Vulkan::ReadAfterPass(dispatch, recorded, name, views);
      if (Trace::DebugDraw::IsActive())
         Trace::DebugDraw::Vulkan::CaptureLumaPass(dispatch, recorded, name, views);
   }
#endif
   return attempt;
}
} // namespace

Math::uint2 GetMipsAndLayers(const DeviceDispatch& dispatch, const Image& image)
{
   if (image.object)
      return {image.object->GetDesc().mips, image.object->GetDesc().layers};
   const auto found = dispatch.objects->images.Find(image.image);
   return found ? Math::uint2{found->mips, found->layers} : Math::uint2{};
}

void FinishDraws([[maybe_unused]] const DeviceDispatch& dispatch)
{
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (dispatch.upscalers)
      SRBridge::Finish(*dispatch.upscalers->session);
#endif
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = IsNeeded() ? Hooks::Vulkan::FindDevice(device) : nullptr;
   if (dispatch && dispatch->draw)
      dispatch->upscalers = std::make_shared<DeviceState>();
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.upscalers)
      return;
   std::scoped_lock lock(dispatch.upscalers->mutex);
   Providers::ForEach(dispatch.upscalers->backends, [](auto& provider) { Deinit(provider.state); });
   dispatch.upscalers->stand_in.reset();
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   SRBridge::Release(*dispatch.upscalers->session);
#endif
}
} // namespace Vulkan

void UpdateAtPresent(VkDevice device)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::shared_ptr<Vulkan::DeviceState> state = dispatch ? dispatch->upscalers : nullptr;
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (!dispatch->is_lost)
   {
      Vulkan::EnsureInitialized(*state, *dispatch);
      if (GetProvider() != Provider::None)
      {
         Vulkan::LumaTaa::PreparePipelines(std::get<Vulkan::LumaTaaProvider>(state->backends.providers).state, *dispatch);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
         Vulkan::SRBridge::PreparePipelines(*state->session, *dispatch);
#endif
      }
   }
   const DeviceData* const data = Devices::Find(device);
   const Resolutions resolutions = data ? data->GetResolutions() : Resolutions{};
   const Selection selection = GetSelection();
   state->fallback.Update(state->record, resolutions.output, selection, std::chrono::steady_clock::now());
   Vulkan::UpdateGuided(state->guided, state->record.ray_reconstruction, resolutions, selection);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Bridge::SetStatus(*state, Vulkan::SRBridge::GetStatus(*state->session));
   Vulkan::MarkPrepared(*state);
#endif
   UpdateAtPresent(state->record, device);
   // A command buffer that uses what goes here keeps it
   const Type selected = state->record.active_provider;
   if (!CanReleaseUnselected(state->record))
      return;
   const uint32_t idle_frames = Resources::Pool::GetOptions().idle_evict_frames;
   if (state->stand_in && state->stand_in_idle_frames < idle_frames && ++state->stand_in_idle_frames == idle_frames)
      state->stand_in.reset();
   Providers::ForEach(state->backends, [&](auto& provider) {
      if constexpr (requires { ReleaseUnused(provider.state, idle_frames); })
         ReleaseUnused(provider.state, idle_frames);
   });
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (Bridge::UpdateUnused(*state, idle_frames))
      Vulkan::SRBridge::ReleaseTextures(*state->session, *dispatch);
#endif
   if (!Providers::ReleaseUnselected(state->backends, selected, idle_frames, [](auto& provider) { ReleaseResources(provider.state); }))
      return;
   if (selected == Type::None)
      state->stand_in.reset();
}

bool Draw(VkCommandBuffer command_buffer, const DrawOverrides& overrides)
{
   using namespace Vulkan;
   if (!IsNeeded() || !Settings::IsEnabled() || !command_buffer)
      return false;
   const DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   // On a lost device no provider can draw, and the helper would start again for nothing
   if (!dispatch || !dispatch->upscalers || dispatch->is_lost)
      return false;
   Tracking::Vulkan::CommandBuffer* const recorded = Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer);
   if (!recorded)
      return false;

   DeviceState& state = *dispatch->upscalers;
   std::scoped_lock lock(state.mutex);
   Hooks::Scope::Guard scope;
   EnsureInitialized(state, *dispatch);
   Record& record = state.record;
   if (std::ranges::none_of(record.capabilities, &Capabilities::supported))
      return false;
   Images images;
   for (size_t i = 0; i < INPUT_COUNT; i++)
   {
      images[i] = Database::Vulkan::FindResource(*dispatch, *recorded, BINDINGS[i].key);
      if (!images[i] && BINDINGS[i].usage != InputUsage::Optional)
         return false;
   }
   const Request request = GetRequest(*dispatch, *recorded, images, overrides);
   const auto is_in_helper = [&](Type type) { return SR::Bridge::IsBridged(state.backends, type); };
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   UpdatePreparation(state, *dispatch, *recorded, images, request, overrides, is_in_helper);
#endif
   return state.fallback.Draw(record, request, std::chrono::steady_clock::now(), is_in_helper,
      [&](Record& drawn, Purpose purpose) {
         Attempt attempt = Run(state, drawn, purpose, *dispatch, *recorded, images, request, overrides);
         attempt.refusal = GetRefusal(*dispatch, std::move(attempt.refusal));
         return attempt;
      });
}

Type GetActiveType(VkDevice device)
{
   const std::shared_ptr<Vulkan::DeviceState> state = Vulkan::FindState(device);
   if (!state)
      return Type::None;
   std::scoped_lock lock(state->mutex);
   return state->record.active_provider;
}

int GetJitterPhases(VkDevice device)
{
   const std::shared_ptr<Vulkan::DeviceState> state = Vulkan::FindState(device);
   if (!state)
      return GetDefaultJitterPhases();
   std::scoped_lock lock(state->mutex);
   return state->record.last_jitter_phases;
}
} // namespace SR
} // namespace Effects
} // namespace Luma
