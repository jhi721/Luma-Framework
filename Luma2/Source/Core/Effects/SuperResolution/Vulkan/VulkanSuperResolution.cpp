#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <expected>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "Draw/Draw.hpp"
#include "Effects/SuperResolution/SuperResolutionProviders.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanDlss.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFfxFsr.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanLumaTaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRefusals.hpp"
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
template <typename ProviderT>
constexpr bool IS_IN_HELPER = requires(ProviderT& provider) { provider.state.session; };

constexpr auto& BINDINGS = INPUT_BINDINGS<Image>;
constexpr size_t OUTPUT = std::ranges::find(BINDINGS, InputUsage::Output, &InputBinding<Image>::usage) - BINDINGS.begin();
using Images = std::array<Image, BINDINGS.size()>;
using ImageLayouts = std::array<VkImageLayout, BINDINGS.size()>;

// Of the output's stand-in: whatever the game's is, a pass converts to it
constexpr VkFormat STAND_IN_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
} // namespace

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   const std::shared_ptr<SRBridge::Session> session = SRBridge::CreateSession();
   // `initialized` is for the providers of the helper, which can restart
   bool own_initialized = false;
#endif
   Backends backends;
   Record record;
   // Written in place of an output that the providers can't write, or that is also an input
   std::shared_ptr<const Allocator::Image> stand_in;
   std::array<Refusals, TYPE_COUNT> refusals;
   Math::uint2 output; // The device's at the last present
   std::vector<std::string> reported; // The refusals already logged
};

namespace {
std::shared_ptr<DeviceState> FindState(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   return dispatch ? dispatch->upscalers : nullptr;
}

// By `type`, or by all of them without one. Each is logged once.
void Refuse(DeviceState& state, Type type, const Request& request, const Refusal& refusal)
{
   for (size_t i = 0; i < TYPE_COUNT; i++)
   {
      if (type == Type::None || type == Type(i))
         state.refusals[i].Refuse(request, refusal, std::chrono::steady_clock::now());
   }
   state.record.force_reset = true; // The history misses a frame
   std::string text = type == Type::None ? std::format("Vulkan: super resolution doesn't run, {}", refusal.reason)
                                         : std::format("Vulkan: super resolution doesn't run with {}, {}", GetTypeName(type), refusal.reason);
   if (std::ranges::contains(state.reported, text))
      return;
   Log::Error("{}", text);
   state.reported.push_back(std::move(text));
}

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
// What the helper said since the last call
void TakeOutcomes(DeviceState& state)
{
   for (SRBridge::Outcome& outcome : SRBridge::TakeOutcomes(*state.session))
   {
      if (!outcome.replied)
      {
         state.record.force_reset = true; // The history misses a frame
         continue;
      }
      Providers::Visit(state.backends, outcome.type, [&]<typename ProviderT>(ProviderT& provider) {
         if constexpr (IS_IN_HELPER<ProviderT>)
         {
            provider.state.phases = outcome.phases;
            provider.state.capabilities.supported = outcome.supported;
         }
         return true;
      });
      state.record.capabilities[size_t(outcome.type)].supported = outcome.supported;
      if (outcome.drew)
         state.refusals[size_t(outcome.type)].Accept(*outcome.request);
      else
      {
         const SettingsData& settings = outcome.request->settings;
         Refuse(state, outcome.type, *outcome.request,
            {std::format("the 64 bit helper couldn't draw {}x{} to {}x{} (see Luma-Upscaler.log)", settings.render_width, settings.render_height, settings.output_width, settings.output_height)});
      }
   }
}
#endif

void EnsureInitialized(DeviceState& state, const DeviceDispatch& dispatch)
{
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   // The helper may never start, and end at any time: until it's back, the providers left are the ones on the game's device
   const bool is_first = !std::exchange(state.own_initialized, true);
   const bool is_known = SRBridge::Connect(*state.session, dispatch) || SRBridge::IsRefused(*state.session);
   TakeOutcomes(state);
   if (!is_first && is_known == state.initialized)
      return;
   state.initialized = is_known;
   const Type last = state.record.active_provider;
   Providers::ForEach(state.backends, [&]<typename ProviderT>(ProviderT& provider) {
      if constexpr (IS_IN_HELPER<ProviderT>)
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
   ChooseActiveProvider(state.record);
   state.record.force_reset |= state.record.active_provider != last;
#else
   if (std::exchange(state.initialized, true))
      return;
   Providers::ForEach(state.backends, [&](auto& provider) {
      Providers::Init(provider, dispatch.device);
      state.record.capabilities[size_t(provider.type)] = provider.state.capabilities;
   });
   ChooseActiveProvider(state.record);
#endif
}

// Which providers can be asked for the draw. Those the game doesn't get now are only looked at: the next present may pick one.
bool CanAsk(DeviceState& state, const Request& request)
{
   const auto now = std::chrono::steady_clock::now();
   const Type active = state.record.active_provider;
   bool can_ask = false;
   for (size_t i = 0; i < TYPE_COUNT; i++)
   {
      const bool allowed = state.refusals[i].CanAsk(request, now, active != Type::None && active != Type(i));
      if (active == Type(i))
         can_ask = allowed;
      else if (allowed)
         state.refusals[i].Allow();
   }
   return can_ask;
}

// The images for a draw, with the views the providers need
struct Bound
{
   Images images;
   Image output; // The entry's, when `images` has its stand-in
   bool dispatches_copy = false; // From there: storage images take a dispatch, which every queue has
};

// The first mip and layer of each: what the providers read or write
std::expected<Bound, Refusal> Bind(DeviceState& state, const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& recorded, Images images, const Request& request)
{
   const Math::uint2 output_size = {request.settings.output_width, request.settings.output_height};
   const auto refuse = [](std::string reason, bool lasting = true) { return std::unexpected(Refusal{std::move(reason), lasting}); };
   Resources::Vulkan::CommandArena* const arena = Database::Vulkan::GetArena(dispatch, recorded);
   if (!arena)
      return refuse("the device is gone");
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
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
   const bool can_clear = state.record.active_provider != Type::Dlss || (target.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT); // As NGX may
   if (is_input || !is_storage || !can_clear)
   {
      bound.dispatches_copy = is_storage && dispatch.creation.HasStorageWithoutFormat();
      if (!bound.dispatches_copy && !(target.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
         return refuse(std::format("\"{}\" is neither a storage image nor a color target", target_name));
      if (!bound.dispatches_copy && !request.has_graphics)
         return refuse(std::format("\"{}\" can only be written by a draw, which its queue doesn't have", target_name));
      const Allocator::ImageDesc desc = {
         .name = "SR output", .format = STAND_IN_FORMAT, .extent = {output_size.x, output_size.y, 1}, .usage = VK_IMAGE_USAGE_STORAGE_BIT};
      if (!state.stand_in || !Allocator::Fits(state.stand_in->GetDesc(), desc))
         state.stand_in = Allocator::Create(Database::Vulkan::GetOwner(dispatch), desc);
      if (!state.stand_in)
         return refuse("the output's stand-in couldn't be made", false);
      bound.output = std::exchange(target,
         Image{.image = state.stand_in->GetHandle(),
            .format = desc.format,
            .extent = desc.extent,
            .range = state.stand_in->GetRange(),
            .usage = desc.usage | VK_IMAGE_USAGE_SAMPLED_BIT,
            .object = state.stand_in});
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

Request GetRequest(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& recorded, const Images& images, const DrawOverrides& overrides)
{
   const DeviceData* const data = Devices::Find(dispatch.device);
   Request request = {.settings = BuildSettingsData(GetOptions(), data ? data->GetResolutions() : Devices::DefaultResolutions(), overrides),
      .has_graphics = !std::ranges::contains(dispatch.creation.compute_families, recorded.queue_family),
      .can_leave_pass = Tracking::Vulkan::GetPassError(recorded, VK_PIPELINE_BIND_POINT_COMPUTE).empty()};
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
      const Image& image = images[i];
      if (!image)
         continue;
      const VkExtent3D size = image.GetSize();
      request.inputs[i] = {.format = image.format,
         .type = image.type,
         .samples = image.samples,
         .usage = image.usage,
         .size = {size.width, size.height},
         .mips_and_layers = GetMipsAndLayers(dispatch, image),
         .has_layout = image.layout != VK_IMAGE_LAYOUT_UNDEFINED};
   }
   return request;
}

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
   Vulkan::EnsureInitialized(*state, *dispatch);
   const DeviceData* const data = Devices::Find(device);
   // Another output is worth asking for, also when the game's module only draws while super resolution is active
   if (const Math::uint2 output = data ? data->GetResolutions().output : state->output; std::exchange(state->output, output) != output)
      state->refusals = {};
   const Type active = state->record.active_provider;
   for (size_t i = 0; i < TYPE_COUNT; i++)
   {
      state->refusals[i].EndFrame(std::chrono::steady_clock::now(), active != Type::None && active != Type(i));
      state->record.capabilities[i].refusal = state->refusals[i].GetReason();
   }
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (const std::string status = Vulkan::SRBridge::GetStatus(*state->session); !status.empty())
   {
      Providers::ForEach(state->backends, [&]<typename ProviderT>(const ProviderT& provider) {
         if constexpr (Vulkan::IS_IN_HELPER<ProviderT>)
            state->record.capabilities[size_t(provider.type)].refusal = status;
      });
   }
#endif
   UpdateAtPresent(state->record, device);
   // A command buffer that uses what goes here keeps it
   const Type selected = state->record.active_provider;
   if (!CanReleaseUnselected(state->record) ||
      !Providers::ReleaseUnselected(state->backends, selected, Resources::Pool::GetOptions().idle_evict_frames, [](auto& provider) { ReleaseResources(provider.state); }))
      return;
   if (selected == Type::None)
      state->stand_in.reset();
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (selected == Type::None || selected == Type::LumaTaa)
      Vulkan::SRBridge::ReleaseTextures(*state->session);
#endif
}

bool Draw(VkCommandBuffer command_buffer, const DrawOverrides& overrides)
{
   using namespace Vulkan;
   if (!IsNeeded() || !Settings::IsEnabled() || !command_buffer)
      return false;
   const DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch || !dispatch->upscalers)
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
   for (size_t i = 0; i < BINDINGS.size(); i++)
   {
      images[i] = Database::Vulkan::FindResource(*dispatch, *recorded, BINDINGS[i].key);
      if (!images[i] && BINDINGS[i].usage != InputUsage::Optional)
         return false;
   }
   const Request request = GetRequest(*dispatch, *recorded, images, overrides);
   if (!CanAsk(state, request))
      return false;
   const Type active = record.active_provider;
   const std::optional<Prepared> prepared = PrepareDraw(record, dispatch->device, overrides);
   if (!prepared)
   {
      Refuse(state, Type::None, request, {"the draw is too small", true});
      return false;
   }
   std::expected<Bound, Refusal> bound = Bind(state, *dispatch, *recorded, std::move(images), request);
   if (!bound)
   {
      Refuse(state, Type::None, request, bound.error());
      return false;
   }
   // The copy of a stand-in may be a draw
   const VkPipelineBindPoint bind_point = bound->output && !bound->dispatches_copy ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE;
   if (const std::string error = Tracking::Vulkan::GetPassError(*recorded, bind_point); !error.empty())
   {
      Refuse(state, Type::None, request, {error, true});
      return false;
   }
   if (!Draw::Vulkan::LeaveRenderPass(command_buffer, "Super Resolution"))
   {
      Refuse(state, Type::None, request, {"its commands couldn't be recorded (see Luma.log)"});
      return false;
   }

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
   std::optional<Refusal> refusal;
   bool is_in_helper = false;
   bool ok = Providers::Visit(state.backends, active, [&]<typename ProviderT>(ProviderT& provider) {
      provider.state.refusal.reset();
      if constexpr (IS_IN_HELPER<ProviderT>)
      {
         is_in_helper = true;
         provider.state.request = std::make_shared<const Request>(request);
      }
      bool drew = UpdateSettings(provider.state, command_buffer, prepared->settings);
      if (drew)
      {
         record.last_jitter_phases = GetJitterPhases(provider.state);
         drew = Evaluate(provider.state, command_buffer, inputs, prepared->params);
      }
      refusal = std::move(provider.state.refusal);
      return drew;
   });
   // What the SDK wrote is there for all that follows
   Tracking::Vulkan::Synchronize(*dispatch, command_buffer);
   Move(command_buffer, *bound, found);
   if (ok && bound->output)
   {
      constexpr std::string_view NAME = "Super Resolution copy";
      const Math::uint2 size = {prepared->settings.output_width, prepared->settings.output_height};
      if (bound->dispatches_copy)
         ok = Draw::Vulkan::DispatchCompute(command_buffer,
            {.name = NAME, .shader = "Copy_CS"_h, .inputs = {.sources = {inputs.output_color, 1}}, .outputs = {bound->output}, .groups = {(size.x + 7) / 8, (size.y + 7) / 8, 1}});
      else
         ok = Draw::Vulkan::DrawFullscreen(command_buffer,
            {.name = NAME, .vertex_shader = "Copy_VS"_h, .pixel_shader = "Copy_PS"_h, .inputs = {.sources = {inputs.output_color, 1}}, .target = bound->output, .viewport_size = size});
      if (!ok && Database::HasShader(dispatch->device, bound->dispatches_copy ? "Copy_CS"_h : "Copy_PS"_h))
         refusal = {"its image couldn't be copied to the output (see Luma.log)"};
   }
   if (ok && !is_in_helper) // The helper tells later (TakeOutcomes)
      state.refusals[size_t(active)].Accept(request);
   else if (refusal)
      Refuse(state, active, request, *refusal);
   FinishDraw(record, dispatch->device, *prepared, ok);
#if DEVELOPMENT
   const Image& written = bound->output ? bound->output : *inputs.output_color;
   const std::array<const Image*, 6> sources = {inputs.source_color, inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha};
   if (Trace::Capture::IsRecording())
      Trace::Vulkan::AddSrPass(*dispatch, command_buffer, DescribeDraw(record, *prepared, ok, bool(bound->output)), sources, written);
   if (Trace::Readback::IsArmed() || Trace::DebugDraw::IsActive())
   {
      std::vector<Trace::Readback::Vulkan::PassView> views = {{Trace::Readback::ViewKind::RenderTarget, 0, &written}};
      for (uint32_t slot = 0; slot < sources.size(); slot++)
         views.push_back({Trace::Readback::ViewKind::ShaderResource, slot, sources[slot]});
      const std::string name = Trace::Vulkan::GetSrPassName(GetTypeName(record.active_provider));
      Trace::Readback::Vulkan::ReadAfterPass(*dispatch, *recorded, name, views);
      if (Trace::DebugDraw::IsActive())
         Trace::DebugDraw::Vulkan::CaptureLumaPass(*dispatch, *recorded, name, views);
   }
#endif
   return ok;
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
