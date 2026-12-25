#include "Effects/SuperResolution/Vulkan/VulkanXeSS.hpp"

#include <algorithm>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "Effects/SuperResolution/XeSSCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"

#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
#include <xess/xess_vk.h>

#include "Effects/SuperResolution/Vulkan/VulkanSdk.hpp"
#endif

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
namespace XeSS {
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
namespace {
using XeSSCommon::Failed;
constexpr uint32_t VENDOR_ID_INTEL = 0x8086;

// XeSS isn't thread safe, and the game frees the command buffers that hold contexts on any thread. Held only during XeSS's own calls.
std::mutex xess_mutex;
} // namespace

struct Library : Sdk::Library
{
   Library() : Sdk::Library(L"XeSS", L"libxess.dll")
   {
      Find(get_version, "xessGetVersion");
      Find(get_instance_extensions, "xessVKGetRequiredInstanceExtensions");
      Find(get_device_extensions, "xessVKGetRequiredDeviceExtensions");
      Find(get_device_features, "xessVKGetRequiredDeviceFeatures");
      Find(create_context, "xessVKCreateContext");
      Find(init, "xessVKInit");
      Find(execute, "xessVKExecute");
      Find(destroy_context, "xessDestroyContext");
      Find(get_optimal_resolution, "xessGetOptimalInputResolution");
      Find(set_velocity_scale, "xessSetVelocityScale");
      Find(set_exposure_multiplier, "xessSetExposureMultiplier");
   }

   decltype(&xessGetVersion) get_version = nullptr;
   decltype(&xessVKGetRequiredInstanceExtensions) get_instance_extensions = nullptr;
   decltype(&xessVKGetRequiredDeviceExtensions) get_device_extensions = nullptr;
   decltype(&xessVKGetRequiredDeviceFeatures) get_device_features = nullptr;
   decltype(&xessVKCreateContext) create_context = nullptr;
   decltype(&xessVKInit) init = nullptr;
   decltype(&xessVKExecute) execute = nullptr;
   decltype(&xessDestroyContext) destroy_context = nullptr;
   decltype(&xessGetOptimalInputResolution) get_optimal_resolution = nullptr;
   decltype(&xessSetVelocityScale) set_velocity_scale = nullptr;
   decltype(&xessSetExposureMultiplier) set_exposure_multiplier = nullptr;
};

struct Context
{
   explicit Context(std::shared_ptr<const Library> library) : library(std::move(library)) {}

   Context(const Context&) = delete;
   Context& operator=(const Context&) = delete;

   ~Context()
   {
      if (!handle)
         return;
      Hooks::Scope::Guard scope;
      std::scoped_lock lock(xess_mutex);
      library->destroy_context(handle);
   }

   const std::shared_ptr<const Library> library;
   xess_context_handle_t handle = nullptr;
   std::optional<uint32_t> flags; // Those it's initialized with
};

namespace {
// What the library asks for and the device doesn't have, empty when nothing is missing. Hooks::Vulkan::DeviceRequirements adds what the card has.
std::string FindMissing(const Library& library, const Hooks::Vulkan::DeviceDispatch& dispatch, uint32_t instance_version)
{
   uint32_t count = 0, api_version = 0;
   const char* const* names = nullptr;
   if (const xess_result_t result = library.get_instance_extensions(&count, &names, &api_version); Failed(result))
      return std::format("an instance it can query ({})", int(result));
   if (instance_version < api_version)
      return std::format("Vulkan {}.{}", VK_API_VERSION_MAJOR(api_version), VK_API_VERSION_MINOR(api_version));
   for (const std::string_view name : std::span(names, count))
   {
      if (name != VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) // Vulkan 1.1 has it
         return std::string(name);
   }
   count = 0;
   if (const xess_result_t result = library.get_device_extensions(dispatch.instance, dispatch.physical_device, &count, &names); Failed(result))
      return std::format("a card with its extensions ({})", int(result));
   for (const std::string_view name : std::span(names, count))
   {
      if (!std::ranges::contains(dispatch.creation.extensions, name))
         return std::string(name);
   }
   void* features = nullptr;
   if (const xess_result_t result = library.get_device_features(dispatch.instance, dispatch.physical_device, &features); Failed(result))
      return std::format("a card with its features ({})", int(result));
   return Hooks::Vulkan::FindMissingFeature(dispatch.creation, features);
}

// The rest is about what it's asked for, the card or the driver
bool CanHeal(xess_result_t result)
{
   return result == XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY || result == XESS_RESULT_ERROR_DEVICE || result == XESS_RESULT_ERROR_OPERATION_IN_PROGRESS ||
      result == XESS_RESULT_ERROR_UNKNOWN;
}

std::expected<std::shared_ptr<Context>, Refusal> CreateContext(const State& state)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state.device);
   if (!dispatch)
      return std::unexpected(Refusal{"the device is gone"});
   auto context = std::make_shared<Context>(state.library);
   xess_result_t result = XESS_RESULT_ERROR_UNKNOWN;
   {
      Hooks::Scope::Guard scope;
      std::scoped_lock lock(xess_mutex);
      result = state.library->create_context(dispatch->instance, dispatch->physical_device, dispatch->device, &context->handle);
   }
   if (!Failed(result) && context->handle)
      return context;
   return std::unexpected(Refusal{std::format("it made no context ({})", int(result)), CanHeal(result)});
}

std::expected<void, Refusal> InitContext(State& state, uint32_t flags)
{
   // One that the GPU may still use isn't initialized again: it lives on in its command buffers
   if (!state.context || state.context->flags)
   {
      std::expected<std::shared_ptr<Context>, Refusal> context = CreateContext(state);
      if (!context)
         return std::unexpected(std::move(context.error()));
      state.context = std::move(*context);
   }
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state.device);
   if (!dispatch)
      return std::unexpected(Refusal{"the device is gone"});
   const SettingsData& settings = state.settings;
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(xess_mutex);
   const xess_vk_init_params_t params = {.outputResolution = {.x = settings.output_width, .y = settings.output_height},
      .qualitySetting = XeSSCommon::SelectQuality(state.library->get_optimal_resolution, state.context->handle, settings),
      .initFlags = flags};
   xess_result_t result = XESS_RESULT_ERROR_UNKNOWN;
   {
      // It uploads its data on the first queue of the device's graphics family, the game's
      const Hooks::Vulkan::ExclusiveQueues queues(*dispatch);
      result = state.library->init(state.context->handle, &params);
   }
   state.context->flags = flags;
   if (Failed(result))
      return std::unexpected(Refusal{std::format("its init failed ({}), {}x{} to {}x{}, flags 0x{:X}", int(result), settings.render_width, settings.render_height,
                                        settings.output_width, settings.output_height, flags),
         CanHeal(result)});
   Log::Info("SR: Vulkan XeSS makes {}x{} from {}x{}, quality {}, flags 0x{:X}", settings.output_width, settings.output_height, settings.render_width, settings.render_height,
      int(params.qualitySetting), flags);
   return {};
}
} // namespace
#else
struct Library
{
};

struct Context
{
};
#endif

bool Init([[maybe_unused]] State& state, [[maybe_unused]] VkDevice device)
{
   Deinit(state);
   state.capabilities.initialized = true;
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = dispatch ? Hooks::Vulkan::FindInstance(dispatch->instance) : nullptr;
   if (!instance)
      return false;
   const auto refuse = [](std::string_view reason) {
      Log::Info("SR: Vulkan XeSS not available, {}", reason);
      return false;
   };
   Hooks::Scope::Guard scope;
   std::expected<std::shared_ptr<const Library>, std::string> library = Sdk::Load<Library>();
   if (!library)
      return refuse(library.error());
   std::string missing;
   xess_version_t version = {};
   {
      // The features it asks for are in its own memory
      std::scoped_lock lock(xess_mutex);
      missing = FindMissing(**library, *dispatch, instance->api_version);
      (*library)->get_version(&version);
   }
   if (!missing.empty())
      return refuse("it needs " + missing);
   state.device = device;
   state.library = std::move(*library);
   // Says whether XeSS runs on the card
   std::expected<std::shared_ptr<Context>, Refusal> context = CreateContext(state);
   if (!context)
   {
      state.library.reset();
      return refuse(context.error().reason);
   }
   state.context = std::move(*context);
   VkPhysicalDeviceProperties properties = {};
   if (instance->get_physical_device_properties)
      instance->get_physical_device_properties(dispatch->physical_device, &properties);
   state.capabilities.supported = true;
   state.capabilities.auto_selectable = properties.vendorID == VENDOR_ID_INTEL;
   state.capabilities.provider_version = std::format("{}.{}.{} (Vulkan)", version.major, version.minor, version.patch);
   Log::Info("SR: Vulkan XeSS {} initialized", state.capabilities.provider_version);
   return true;
#else
   return false;
#endif
}

void ReleaseResources(State& state)
{
   state.context.reset();
   state.contexts.Clear();
}

void Deinit(State& state)
{
   state = {};
}

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] VkCommandBuffer command_buffer, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   if (!state.capabilities.supported)
      return false;
   if (state.settings != settings)
   {
      // The next one is initialized at the draw: its flags also depend on the inputs
      if (!state.context || state.context->flags)
         ReleaseResources(state);
      state.settings = settings;
   }
   return true;
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] VkCommandBuffer command_buffer,
   [[maybe_unused]] const DrawInputs<Resources::Database::Vulkan::Image>& inputs, [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   using Sdk::GetViewInfo;
   using View = xess_vk_image_view_info;
   const bool has_exposure = inputs.exposure && !state.settings.auto_exposure;
   const uint32_t flags = XeSSCommon::GetInitFlags(state.settings, has_exposure, inputs.bias_mask != nullptr);
   if (state.context && state.context->flags)
      state.context = state.contexts.Find(command_buffer);
   if (!state.context || state.context->flags != flags)
   {
      if (state.context)
         state.contexts.Clear();
      if (std::expected<void, Refusal> result = InitContext(state, flags); !result)
      {
         state.context.reset();
         state.refusal = std::move(result.error());
         return false;
      }
      state.contexts.Add(state.context);
   }
   Resources::Database::Vulkan::Reference(command_buffer, state.context);
   const float inverse_pre_exposure = params.pre_exposure == 0.f ? 1.f : (1.f / params.pre_exposure);
   const xess_vk_execute_params_t execution = {
      .colorTexture = GetViewInfo<View>(*inputs.source_color),
      .velocityTexture = GetViewInfo<View>(*inputs.motion_vectors),
      .depthTexture = GetViewInfo<View>(*inputs.depth_buffer),
      .exposureScaleTexture = has_exposure ? GetViewInfo<View>(*inputs.exposure) : View{},
      .responsivePixelMaskTexture = inputs.bias_mask ? GetViewInfo<View>(*inputs.bias_mask) : View{},
      .outputTexture = GetViewInfo<View>(*inputs.output_color),
      .jitterOffsetX = params.jitter_x,
      .jitterOffsetY = params.jitter_y,
      .exposureScale = has_exposure ? 1.f : inverse_pre_exposure,
      .resetHistory = params.reset || !state.contexts.HasHistory(),
      .inputWidth = params.render_width,
      .inputHeight = params.render_height,
   };
   Hooks::Scope::Guard scope;
   std::unique_lock lock(xess_mutex);
   const xess_context_handle_t context = state.context->handle;
   state.library->set_velocity_scale(context, params.mvs_scale.x, params.mvs_scale.y);
   // XeSS takes the texture instead of "exposureScale", so the pre-exposure goes through the multiplier it applies to either
   state.library->set_exposure_multiplier(context, has_exposure ? inverse_pre_exposure : 1.f);
   const xess_result_t result = state.library->execute(context, command_buffer, &execution);
   lock.unlock(); // A context that goes takes it
   if (!Failed(result))
      state.contexts.Use(command_buffer);
   else
   {
      state.refusal = {std::format("its execution failed ({})", int(result)), CanHeal(result)};
      ReleaseResources(state); // It may take itself for set up
   }
   return !Failed(result);
#else
   return false;
#endif
}

int GetJitterPhases(const State& state)
{
   return XeSSCommon::ComputeJitterPhases(state.settings);
}
} // namespace XeSS
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
