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

#include "Compatibility/DXGI/DXGIFidelityFXSpoofing.hpp"
#include "Compatibility/Vulkan/VulkanFidelityFXSpoofing.hpp"
#include "Draw/Draw.hpp"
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

namespace Spoofing = Compatibility::FidelityFX::Spoofing;
using ::FidelityFX::Fsr4Model;

// A card the library gives each of its INT8 models to. FP8 isn't among them: its matrices of 16x16x16 are AMD's only, NVIDIA's driver crashes on
// them.
struct ModelAsic
{
   Fsr4Model model;
   Spoofing::Asic asic;
};

constexpr std::array MODEL_ASICS = {ModelAsic{Fsr4Model::Int8, Spoofing::RDNA3}, ModelAsic{Fsr4Model::Int8Rdna2, {143, 0x28}}, ModelAsic{Fsr4Model::Int8Lite, {150, 1}}};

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
   // Only for an instance that Luma couldn't raise. What FSR 3 needs at least isn't documented, and it never ran on 1.0.
   if (api_version < VK_API_VERSION_1_1)
      return "Vulkan 1.1";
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

// What the spoofed card gets for the user's choice
const ModelAsic& GetModel(const State& state, Fsr4Model model)
{
   const auto found = std::ranges::find(MODEL_ASICS, Spoofing::Vulkan::ResolveFsr4Model(state.capabilities.fsr4_supported_models, model), &ModelAsic::model);
   return found != MODEL_ASICS.end() ? *found : MODEL_ASICS.front();
}

// The library's first version of that major one, for the real card or the given one
std::optional<Version> FindVersion(const Library& library, VkDeviceContext device, bool fsr4, const Spoofing::Asic* asic = nullptr)
{
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(ffx_mutex);
   const Spoofing::Scope spoofing(asic ? library.module : nullptr, asic ? *asic : Spoofing::RDNA3);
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

// Whether the library can read it as it is: its views are of every layer, and its barriers of every mip, and of a depth without its stencil
bool IsWhole(const DeviceDispatch& dispatch, const Image& image)
{
   constexpr VkImageAspectFlags DEPTH_STENCIL = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   return GetMipsAndLayers(dispatch, image) == Math::uint2{1, 1} &&
      (Utils::Format::Vulkan::GetAspects(image.format) != DEPTH_STENCIL || dispatch.creation.Has(UpscalerFeature::SeparateDepthStencilLayouts));
}

// Holds the values of any format of GetFormat, and shaders write it on every device
VkFormat GetCopyFormat(VkFormat format)
{
   if (Utils::Format::Vulkan::GetAspects(format) & VK_IMAGE_ASPECT_DEPTH_BIT)
      return VK_FORMAT_R32_SFLOAT;
   switch (format)
   {
   case VK_FORMAT_R8_UNORM:
   case VK_FORMAT_R16_UNORM:
   case VK_FORMAT_R16_SNORM:
   case VK_FORMAT_R16_SFLOAT:
   case VK_FORMAT_R32_SFLOAT: return VK_FORMAT_R32_SFLOAT;
   case VK_FORMAT_R32G32_SFLOAT:
   case VK_FORMAT_R32G32B32A32_SFLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
   default: return VK_FORMAT_R16G16B16A16_SFLOAT;
   }
}

// The mip and layer that `image` is of, in an image of Luma's. By a shader: games leave the usage for copies out.
std::expected<Image, Refusal> Copy(VkCommandBuffer command_buffer, const Image& image, std::string_view name)
{
   const VkExtent3D size = image.GetSize();
   Image copy = Resources::Allocator::Vulkan::AcquireTransient(
      command_buffer, {.width = size.width, .height = size.height, .format = GetCopyFormat(image.format), .usage = VK_IMAGE_USAGE_STORAGE_BIT});
   if (!copy)
      return std::unexpected(Refusal{std::format("the device has no memory for a copy of the {}", name), true});
   if (!Draw::Vulkan::DispatchCompute(command_buffer,
          {.name = "Super Resolution input copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&image, 1}}, .outputs = {copy}, .groups = {(size.width + 7) / 8, (size.height + 7) / 8, 1}}))
      return std::unexpected(Refusal{std::format("the {} couldn't be copied (see Luma.log)", name), true});
   return copy;
}

std::expected<FfxApiResource, std::string> GetResource(const Image& image, std::string_view name, bool output)
{
   const FfxApiSurfaceFormat format = GetFormat(image.format);
   if (format == FFX_API_SURFACE_FORMAT_UNKNOWN)
      return std::unexpected(std::format("FSR doesn't have the format of the {} (VkFormat {})", name, uint32_t(image.format)));
   FfxApiResource resource = {};
   resource.resource = image.image;
   resource.state = output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
   resource.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   resource.description.format = format;
   resource.description.width = image.extent.width;
   resource.description.height = image.extent.height;
   resource.description.depth = 1;
   resource.description.mipCount = 1;
   resource.description.usage = output ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
   if (image.range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)
   {
      resource.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;
      if (Utils::Format::Vulkan::GetAspects(image.format) & VK_IMAGE_ASPECT_STENCIL_BIT)
         resource.description.usage |= FFX_API_RESOURCE_USAGE_STENCILTARGET;
   }
   return resource;
}

// The rest is about what it's asked for, or the dll
bool CanHeal(ffxReturnCode_t result)
{
   return result == FFX_API_RETURN_ERROR || result == FFX_API_RETURN_ERROR_RUNTIME_ERROR || result == FFX_API_RETURN_ERROR_MEMORY;
}

std::expected<std::shared_ptr<Context>, Refusal> CreateContext(const State& state, const DeviceDispatch& dispatch, const SettingsData& settings)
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
   const ModelAsic& model = GetModel(state, settings.fsr4_model);
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(ffx_mutex);
   const Spoofing::Scope spoofing(state.spoof_amd ? state.library->module : nullptr, model.asic);
   if (const ffxReturnCode_t result = state.library->create_context(&context->handle, &desc.header, nullptr); result != FFX_API_RETURN_OK)
   {
      context->handle = nullptr;
      return std::unexpected(Refusal{std::format("it made no context ({}), {}x{} to {}x{}, flags 0x{:X}", result, settings.render_width, settings.render_height,
                                        settings.output_width, settings.output_height, desc.flags),
         CanHeal(result)});
   }
   ffxQueryDescUpscaleGetJitterPhaseCount phases = {};
   phases.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
   phases.renderWidth = settings.render_width;
   phases.displayWidth = settings.output_width;
   phases.pOutPhaseCount = &context->jitter_phases;
   state.library->query(&context->handle, &phases.header);
   Log::Info("SR: Vulkan {} makes {}x{} from {}x{}, flags 0x{:X}{}", GetName(state.want_fsr4), settings.output_width, settings.output_height, settings.render_width,
      settings.render_height, desc.flags, state.spoof_amd ? std::format(", model {}", ::FidelityFX::FSR4_MODEL_LABELS[size_t(model.model)]) : "");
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
   const Spoofing::Vulkan::Fsr4Choice choice = Spoofing::Vulkan::ChooseFsr4(properties.vendorID, properties.deviceID, properties.deviceName);
   state.capabilities.auto_selectable = !want_fsr4 || choice.auto_selectable;
   if (const std::string missing = FindMissing(*dispatch, want_fsr4, std::min(instance->api_version, properties.apiVersion)); !missing.empty())
      return refuse(std::format("the device has no {}", missing));
   std::expected<std::shared_ptr<const Library>, std::string> library = Sdk::Load<Library>();
   if (!library)
      return refuse(library.error());
   std::optional<Version> version;
   state.spoof_amd = want_fsr4 && choice.spoofed_models != 0 && Spoofing::Vulkan::Init();
   if (state.spoof_amd)
   {
      for (const ModelAsic& model : MODEL_ASICS)
      {
         if (!::FidelityFX::SupportsFsr4Model(choice.spoofed_models, model.model))
            continue;
         if (const std::optional<Version> found = FindVersion(**library, GetDeviceContext(*dispatch), want_fsr4, &model.asic))
         {
            state.capabilities.fsr4_supported_models |= ::FidelityFX::Fsr4ModelBit(model.model);
            version = version ? version : found;
         }
      }
   }
   else
      version = FindVersion(**library, GetDeviceContext(*dispatch), want_fsr4);
   if (!version)
      return refuse("amd_fidelityfx_upscaler_vk.dll has no version of it for this card");
   state.device = device;
   state.library = std::move(*library);
   state.version_id = version->id;
   state.capabilities.supported = true;
   state.capabilities.provider_version = version->name + " (Vulkan)";
   Log::Info("SR: Vulkan FSR {} initialized{}", state.capabilities.provider_version, state.spoof_amd ? " (AMD GPU spoofed)" : "");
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
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   if (!state.capabilities.supported)
      return false;
   // The ones before live on in their command buffers
   if (state.settings != settings)
      ReleaseResources(state);
   state.context = state.contexts.Find(command_buffer);
   if (state.context)
      return true;
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state.device);
   if (!dispatch)
      return false;
   state.settings = settings;
   std::expected<std::shared_ptr<Context>, Refusal> context = CreateContext(state, *dispatch, settings);
   if (!context)
   {
      state.refusal = std::move(context.error());
      return false;
   }
   state.context = std::move(*context);
   state.contexts.Add(state.context);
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
         state.refusal = {"the device has no memory for an exposure", true};
         return false;
      }
      exposure = &state.neutral_exposure;
      Resources::Database::Vulkan::Reference(command_buffer, state.neutral_exposure.object);
   }

   ffxDispatchDescUpscale desc = {};
   FfxCommon::SetDispatchValues(desc, state.settings, params);
   desc.reset |= !state.contexts.HasHistory();
   desc.commandList = command_buffer;
   // The debug view of its Vulkan library writes to an image in the wrong layout
   if (state.want_fsr4)
      desc.flags &= ~uint32_t(FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW);
   const auto set = [&](FfxApiResource& resource, const Image* image, std::string_view name, bool output = false) {
      if (!image)
         return true;
      // Before a copy, whose format is another
      std::expected<FfxApiResource, std::string> result = GetResource(*image, name, output);
      if (!result)
      {
         state.refusal = {std::move(result.error())};
         return false;
      }
      // The output is whole: Bind's stand-in where the game's isn't
      if (!output && !IsWhole(*dispatch, *image))
      {
         std::expected<Image, Refusal> copy = Copy(command_buffer, *image, name);
         if (!copy)
         {
            if (Resources::Database::HasShader(state.device, "Copy_CS"_h)) // Otherwise it still compiles
               state.refusal = std::move(copy.error());
            return false;
         }
         result = GetResource(*copy, name, output);
      }
      resource = *result;
      return true;
   };
   if (!set(desc.color, inputs.source_color, "color") || !set(desc.depth, inputs.depth_buffer, "depth") || !set(desc.motionVectors, inputs.motion_vectors, "motion vectors") ||
      !set(desc.exposure, exposure, "exposure") || !set(desc.reactive, inputs.bias_mask, "reactive mask") ||
      !set(desc.transparencyAndComposition, inputs.transparency_alpha, "transparency mask") || !set(desc.output, inputs.output_color, "output", true))
      return false;
   Resources::Database::Vulkan::Reference(command_buffer, state.context);
   Hooks::Scope::Guard scope;
   std::unique_lock lock(ffx_mutex);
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
   lock.unlock(); // A context that goes takes it
   if (result == FFX_API_RETURN_OK)
      state.contexts.Use(command_buffer);
   else
   {
      state.refusal = {std::format("its execution failed ({})", result), CanHeal(result)};
      ReleaseResources(state); // It may take itself for set up
   }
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
