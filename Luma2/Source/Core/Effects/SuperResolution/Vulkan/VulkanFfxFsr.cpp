#include "Effects/SuperResolution/Vulkan/VulkanFfxFsr.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Hooks/Vulkan/VulkanUpscalerFeatures.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Utils/Strings.hpp"

#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
#include "Effects/SuperResolution/FfxCommon.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFfxFormat.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSdk.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#endif

namespace Luma::Effects::SR::Vulkan::FfxFsr {
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
namespace {
using Hooks::Vulkan::DeviceDispatch;
using Hooks::Vulkan::UpscalerFeature;
using Resources::Database::Vulkan::Image;

// Of the SDK's ffx_api_vk.h, which comes with another copy of ffx_api.h (FidelityFX\FG): the two can't be in one file
struct VkDeviceContext
{
   VkDevice device;
   VkPhysicalDevice physical_device;
   PFN_vkGetDeviceProcAddr get_device_proc_addr;
};

struct CreateBackendVkDesc
{
   ffxCreateContextDescHeader header;
   VkDeviceContext device_context;
};

constexpr ffxStructType_t CREATE_BACKEND_VK_TYPE = FFX_API_MAKE_BACKEND_SUB_ID(FFX_API_BACKEND_ID_VK, 0x03);

constexpr uint32_t VENDOR_ID_AMD = 0x1002;

// The library keeps the last device it was given in a global, and the game frees the command buffers that hold contexts on any thread. Held only
// during its own calls.
std::mutex ffx_mutex;

std::string_view GetName(bool fsr4)
{
   return fsr4 ? "FSR 4" : "FSR 3";
}

void OnMessage(uint32_t type, const wchar_t* message)
{
#if !DEVELOPMENT && !TEST
   if (type != FFX_API_MESSAGE_TYPE_ERROR)
      return;
#endif
   const std::string text = Utils::Strings::ToUtf8(message ? message : L"");
   static std::mutex mutex;
   static std::unordered_set<std::string> seen;
   {
      std::scoped_lock lock(mutex);
      if (!seen.emplace(text).second)
         return;
   }
   if (type == FFX_API_MESSAGE_TYPE_ERROR)
      Log::Error("SR: Vulkan FSR says: {}", text);
   else
      Log::Warning("SR: Vulkan FSR says: {}", text);
}
} // namespace

// Shared by FSR 3 and 4
struct Library : Sdk::Library
{
   Library() : Sdk::Library(L"FidelityFXSR", L"amd_fidelityfx_upscaler_vk.dll")
   {
      Find(create_context, "ffxCreateContext");
      Find(destroy_context, "ffxDestroyContext");
      Find(configure, "ffxConfigure");
      Find(query, "ffxQuery");
      Find(dispatch, "ffxDispatch");
   }

   PfnFfxCreateContext create_context = nullptr;
   PfnFfxDestroyContext destroy_context = nullptr;
   PfnFfxConfigure configure = nullptr;
   PfnFfxQuery query = nullptr;
   PfnFfxDispatch dispatch = nullptr;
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
      std::scoped_lock lock(ffx_mutex);
      library->destroy_context(&handle, nullptr);
   }

   const std::shared_ptr<const Library> library;
   ffxContext handle = nullptr;
   int32_t jitter_phases = 0;
};

namespace {
// What FSR needs and the device doesn't have, empty when nothing is missing. The library doesn't check: it chooses its shaders by what the card
// has. Hooks::Vulkan::DeviceRequirements turns that on.
std::string FindMissing(const DeviceDispatch& dispatch, bool fsr4, uint32_t api_version)
{
   using enum UpscalerFeature;
   if (!dispatch.creation.HasStorageWithoutFormat())
      return "storage images without their format in the shader";
   if (!dispatch.creation.shader_int16)
      return "shaderInt16";
   std::vector<UpscalerFeature> needed = {PartiallyBound};
   if (dispatch.creation.Has(Float16))
      needed.push_back(Storage16);
   if (fsr4)
   {
      // Its shaders are SPIR-V 1.5
      if (api_version < VK_API_VERSION_1_2)
         return "Vulkan 1.2";
      needed.append_range(std::array{Float16, Storage16, Int8, IntegerDotProduct, SubgroupSizeControl, DerivativeGroupLinear});
   }
   return Hooks::Vulkan::FindMissingFeature(dispatch.creation, Hooks::Vulkan::SDK_FSR, needed);
}

struct Version
{
   uint64_t id = 0;
   std::string name;
};

// The library's first version of that major one
std::optional<Version> FindVersion(const Library& library, VkDeviceContext device, bool fsr4)
{
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(ffx_mutex);
   uint64_t count = 0;
   ffxQueryDescGetVersions desc = {};
   desc.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
   desc.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
   desc.device = &device;
   desc.outputCount = &count;
   if (library.query(nullptr, &desc.header) != FFX_API_RETURN_OK || count == 0)
      return std::nullopt;
   std::vector<uint64_t> ids(count);
   std::vector<const char*> names(count);
   desc.versionIds = ids.data();
   desc.versionNames = names.data();
   if (library.query(nullptr, &desc.header) != FFX_API_RETURN_OK)
      return std::nullopt;
   for (size_t i = 0; i < std::min<size_t>(count, names.size()); i++)
   {
      if (names[i] && std::string_view(names[i]).starts_with(fsr4 ? "4." : "3."))
         return Version{ids[i], names[i]};
   }
   return std::nullopt;
}

VkDeviceContext GetDeviceContext(const DeviceDispatch& dispatch)
{
   return {dispatch.device, dispatch.physical_device, dispatch.get_device_proc_addr};
}

// The library only takes whole images: its views are of every layer, and its barriers of every mip too
std::expected<FfxApiResource, std::string> GetResource(const DeviceDispatch& dispatch, const Image* image, std::string_view name, bool output = false)
{
   FfxApiResource resource = {};
   if (!image || !*image)
      return resource;
   if (image->type != VK_IMAGE_TYPE_2D || GetMipsAndLayers(dispatch, *image) != Math::uint2{1, 1})
      return std::unexpected(std::format("the {} is an image with several mips or layers, which FSR can't take", name));
   const FfxApiSurfaceFormat format = GetFormat(image->format);
   if (format == FFX_API_SURFACE_FORMAT_UNKNOWN)
      return std::unexpected(std::format("FSR doesn't have the format of the {} (VkFormat {})", name, uint32_t(image->format)));
   resource.resource = image->image;
   resource.state = output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
   resource.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   resource.description.format = format;
   resource.description.width = image->extent.width;
   resource.description.height = image->extent.height;
   resource.description.depth = 1;
   resource.description.mipCount = 1;
   resource.description.usage = output ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
   if (image->range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
   {
      resource.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;
      if (Utils::Format::Vulkan::GetAspects(image->format) & VK_IMAGE_ASPECT_STENCIL_BIT)
      {
         // Its barriers leave the stencil out
         if (!dispatch.creation.Has(UpscalerFeature::SeparateDepthStencilLayouts))
            return std::unexpected("the device has no separateDepthStencilLayouts for a depth with a stencil");
         resource.description.usage |= FFX_API_RESOURCE_USAGE_STENCILTARGET;
      }
   }
   return resource;
}

std::expected<std::shared_ptr<Context>, std::string> CreateContext(const State& state, const DeviceDispatch& dispatch, const SettingsData& settings)
{
   ffxOverrideVersion version = {};
   version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
   version.versionId = state.version_id;
   ffxCreateContextDescUpscaleVersion api_version = {};
   api_version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &version.header};
   api_version.version = FFX_UPSCALER_VERSION;
   CreateBackendVkDesc backend = {.header = {CREATE_BACKEND_VK_TYPE, &api_version.header}, .device_context = GetDeviceContext(dispatch)};
   ffxCreateContextDescUpscale desc = {};
   FfxCommon::SetCreateValues(desc, settings);
   desc.header.pNext = &backend.header;
   desc.fpMessage = OnMessage;

   auto context = std::make_shared<Context>(state.library);
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(ffx_mutex);
   if (const ffxReturnCode_t result = state.library->create_context(&context->handle, &desc.header, nullptr); result != FFX_API_RETURN_OK)
   {
      context->handle = nullptr;
      return std::unexpected(std::format("it made no context ({}), {}x{} to {}x{}, flags 0x{:X}", result, settings.render_width, settings.render_height, settings.output_width,
         settings.output_height, desc.flags));
   }
   ffxQueryDescUpscaleGetJitterPhaseCount phases = {};
   phases.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
   phases.renderWidth = settings.render_width;
   phases.displayWidth = settings.output_width;
   phases.pOutPhaseCount = &context->jitter_phases;
   state.library->query(&context->handle, &phases.header);
   Log::Info("SR: Vulkan {} makes {}x{} from {}x{}, flags 0x{:X}", GetName(state.want_fsr4), settings.output_width, settings.output_height, settings.render_width,
      settings.render_height, desc.flags);
   return context;
}
} // namespace
#else
struct Library
{
};

struct Context
{
   int32_t jitter_phases = 0;
};
#endif

bool Init(State& state, [[maybe_unused]] VkDevice device, bool want_fsr4)
{
   Deinit(state);
   state.want_fsr4 = want_fsr4;
   state.capabilities.initialized = true;
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = dispatch ? Hooks::Vulkan::FindInstance(dispatch->instance) : nullptr;
   if (!instance || !instance->get_physical_device_properties)
      return false;
   const auto refuse = [&](std::string_view reason) {
      Log::Info("SR: Vulkan {} not available, {}", GetName(want_fsr4), reason);
      return false;
   };
   Hooks::Scope::Guard scope;
   VkPhysicalDeviceProperties properties = {};
   instance->get_physical_device_properties(dispatch->physical_device, &properties);
   // AMD's own requirement, and there is no other card's driver to pretend to be one here
   if (want_fsr4 && properties.vendorID != VENDOR_ID_AMD)
      return refuse("it needs an AMD card");
   if (const std::string missing = FindMissing(*dispatch, want_fsr4, std::min(instance->api_version, properties.apiVersion)); !missing.empty())
      return refuse(std::format("the device has no {}", missing));
   std::expected<std::shared_ptr<const Library>, std::string> library = Sdk::Load<Library>();
   if (!library)
      return refuse(library.error());
   const std::optional<Version> version = FindVersion(**library, GetDeviceContext(*dispatch), want_fsr4);
   if (!version)
      return refuse("amd_fidelityfx_upscaler_vk.dll has no version of it for this card");
   state.device = device;
   state.library = std::move(*library);
   state.version_id = version->id;
   state.capabilities.supported = true;
   state.capabilities.provider_version = version->name + " (Vulkan)";
   Log::Info("SR: Vulkan FSR {} initialized", state.capabilities.provider_version);
   return true;
#else
   return false;
#endif
}

void ReleaseResources(State& state)
{
   state.context.reset();
}

void Deinit(State& state)
{
   state = {};
}

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] VkCommandBuffer command_buffer, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   if (!state.capabilities.supported)
      return false;
   if (state.context && state.settings == settings)
      return true;
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state.device);
   if (!dispatch)
      return false;
   // The one before lives on in its command buffers
   state.context.reset();
   state.settings = settings;
   std::expected<std::shared_ptr<Context>, std::string> context = CreateContext(state, *dispatch, settings);
   if (!context)
   {
      state.refusal = {std::move(context.error())};
      return false;
   }
   state.context = std::move(*context);
   return true;
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] VkCommandBuffer command_buffer,
   [[maybe_unused]] const DrawInputs<Resources::Database::Vulkan::Image>& inputs, [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state.device);
   if (!state.context || !dispatch)
      return false;
   const Image* exposure = inputs.exposure;
   if (!exposure && !state.settings.auto_exposure)
   {
      constexpr float ONE = 1.f;
      const std::span<const std::byte> data = std::as_bytes(std::span(&ONE, 1));
      if (!state.neutral_exposure)
         state.neutral_exposure =
            Resources::Database::Vulkan::CreateTexture(*dispatch, {.name = "SR neutral exposure", .format = VK_FORMAT_R32_SFLOAT}, {data.begin(), data.end()});
      if (!state.neutral_exposure)
      {
         state.refusal = {"the device has no memory for an exposure"};
         return false;
      }
      exposure = &state.neutral_exposure;
      Resources::Database::Vulkan::Reference(command_buffer, state.neutral_exposure.object);
   }

   ffxDispatchDescUpscale desc = {};
   FfxCommon::SetDispatchValues(desc, state.settings, params);
   desc.commandList = command_buffer;
   const auto set = [&](FfxApiResource& resource, const Image* image, std::string_view name, bool output = false) {
      std::expected<FfxApiResource, std::string> result = GetResource(*dispatch, image, name, output);
      if (result)
         resource = *result;
      else
         state.refusal = {std::move(result.error()), true};
      return result.has_value();
   };
   if (!set(desc.color, inputs.source_color, "color") || !set(desc.depth, inputs.depth_buffer, "depth") || !set(desc.motionVectors, inputs.motion_vectors, "motion vectors") ||
      !set(desc.exposure, exposure, "exposure") || !set(desc.reactive, inputs.bias_mask, "reactive mask") ||
      !set(desc.transparencyAndComposition, inputs.transparency_alpha, "transparency mask") || !set(desc.output, inputs.output_color, "output", true))
      return false;
   Resources::Database::Vulkan::Reference(command_buffer, state.context);
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(ffx_mutex);
   if (!state.want_fsr4)
   {
      float velocity = params.fsr_velocity_factor;
      ffxConfigureDescUpscaleKeyValue factor = {};
      factor.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
      factor.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
      factor.ptr = &velocity;
      state.library->configure(&state.context->handle, &factor.header);
   }
   const ffxReturnCode_t result = state.library->dispatch(&state.context->handle, &desc.header);
   if (result != FFX_API_RETURN_OK)
      state.refusal = {std::format("its execution failed ({})", result)};
   return result == FFX_API_RETURN_OK;
#else
   return false;
#endif
}

int GetJitterPhases(const State& state)
{
   return state.context && state.context->jitter_phases > 0 ? state.context->jitter_phases : GetDefaultJitterPhases();
}
} // namespace Luma::Effects::SR::Vulkan::FfxFsr
