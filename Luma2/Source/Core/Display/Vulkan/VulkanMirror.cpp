#include "Display/Vulkan/VulkanMirror.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <expected>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Display/DisplayComposition.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanComposition.hpp"
#include "Display/Vulkan/VulkanSurface.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#endif
#include "Utils/Vulkan/VulkanMemory.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
namespace {
struct Mirror
{
   VkDevice device = VK_NULL_HANDLE;
   PFN_vkDestroyImage destroy_image = nullptr;
   PFN_vkFreeMemory free_memory = nullptr;
   VkSurfaceKHR surface = VK_NULL_HANDLE;
   HWND window = nullptr;
   VkExtent2D game_size = {};
   Math::float2 source_scale = {1.f, 1.f}; // The game's size over the real one
   VkFormat game_format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR game_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   OutputMode output = OutputMode::Sdr;
   System::Display::Info display;
   std::vector<VkImage> images;
   std::vector<VkDeviceMemory> memories;
   std::unique_ptr<Display::Composition::Vulkan::Renderer> renderer;
   std::shared_ptr<Resources::Upgrade::Vulkan::DeviceState> upgrades; // Null when nothing is upgraded
   // The user or the display wants SDR on an HDR swapchain: the shaders make it
   bool shader_sdr = false;
   bool hdr_requested = false;
   bool asks_replacement = false; // From the game's next present that works
   bool failed_logged = false;
   std::optional<OutputMode> pending_logged;

   ~Mirror()
   {
      Hooks::Scope::Guard scope;
      renderer.reset();
      for (const VkImage image : images)
      {
         if (upgrades)
            Resources::Upgrade::Vulkan::RemoveImage(*upgrades, image);
         destroy_image(device, image, nullptr);
      }
      for (const VkDeviceMemory memory : memories)
         free_memory(device, memory, nullptr);
   }
};

std::mutex mirrors_mutex;
// Never destroyed: a game can exit with its device alive, and the driver and the layers are gone before the static destructors
auto& mirrors = *new std::map<SwapchainKey, std::shared_ptr<Mirror>>;

std::shared_ptr<Mirror> FindMirror(VkDevice device, VkSwapchainKHR swapchain)
{
   std::scoped_lock lock(mirrors_mutex);
   const auto it = mirrors.find({device, swapchain});
   return it != mirrors.end() ? it->second : nullptr;
}

// Whose display settings the shaders have, null for a swapchain without one. Only compared: a new one's are applied when it's made.
std::atomic<const Mirror*> applied_mirror = nullptr;

std::mutex status_mutex;
std::optional<Status> status;

using Utils::Format::Vulkan::IsSrgb;

bool IsPq(VkColorSpaceKHR color_space)
{
   return color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT;
}

bool GameRequestsHdr(VkColorSpaceKHR color_space)
{
   return IsPq(color_space) || color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
}

std::vector<VkSurfaceFormatKHR> GetSurfaceFormats(const DeviceDispatch& dispatch, VkSurfaceKHR surface)
{
   Hooks::Scope::Guard scope; // Not what the game sees of the surface
   std::vector<VkSurfaceFormatKHR> formats;
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   uint32_t count = 0;
   if (!instance || !instance->get_physical_device_surface_formats ||
      instance->get_physical_device_surface_formats(dispatch.physical_device, surface, &count, nullptr) != VK_SUCCESS)
      return formats;
   formats.resize(count);
   if (instance->get_physical_device_surface_formats(dispatch.physical_device, surface, &count, formats.data()) < VK_SUCCESS)
      count = 0;
   formats.resize(count);
   return formats;
}

// What the surface can present the output mode with. SDR keeps the game's format when it can, without sRGB: composition encodes.
std::optional<VkSurfaceFormatKHR> FindFormat(std::span<const VkSurfaceFormatKHR> supported, OutputMode output, VkFormat game)
{
   std::vector<VkFormat> formats;
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   switch (output)
   {
   case OutputMode::Hdr10:
      formats = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32};
      color_space = VK_COLOR_SPACE_HDR10_ST2084_EXT;
      break;
   case OutputMode::ScRgb:
      formats = {VK_FORMAT_R16G16B16A16_SFLOAT};
      color_space = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
      break;
   default:
      if (!IsSrgb(game) && game != VK_FORMAT_R16G16B16A16_SFLOAT)
         formats.push_back(game);
      formats.insert(formats.end(), {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A8B8G8R8_UNORM_PACK32});
      break;
   }
   for (const VkFormat format : formats)
   {
      for (const VkSurfaceFormatKHR& found : supported)
      {
         if (found.format == format && found.colorSpace == color_space)
            return found;
      }
   }
   return std::nullopt;
}

struct Output
{
   OutputMode mode = OutputMode::Sdr;
   VkSurfaceFormatKHR format = {};
};

// The output mode wanted or the closest one the surface can present
std::optional<Output> FindOutput(const DeviceDispatch& dispatch, VkSurfaceKHR surface, OutputMode desired, VkFormat game)
{
   const std::vector<VkSurfaceFormatKHR> supported = GetSurfaceFormats(dispatch, surface);
   std::vector<OutputMode> outputs = {desired};
   if (desired != OutputMode::Sdr)
      outputs.insert(outputs.end(), {desired == OutputMode::Hdr10 ? OutputMode::ScRgb : OutputMode::Hdr10, OutputMode::Sdr});
   for (const OutputMode output : outputs)
   {
      if (const std::optional<VkSurfaceFormatKHR> format = FindFormat(supported, output, game))
         return Output{output, *format};
      Log::Warning("Swapchain: the surface can't present {}", GetName(output));
   }
   return std::nullopt;
}

size_t GetSize(VkStructureType type)
{
   switch (type)
   {
   case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT: return sizeof(VkSurfaceFullScreenExclusiveInfoEXT);
   case VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT: return sizeof(VkSurfaceFullScreenExclusiveWin32InfoEXT);
   case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT: return sizeof(VkSwapchainPresentModesCreateInfoEXT);
   case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT: return sizeof(VkSwapchainPresentScalingCreateInfoEXT);
   case VK_STRUCTURE_TYPE_DEVICE_GROUP_SWAPCHAIN_CREATE_INFO_KHR: return sizeof(VkDeviceGroupSwapchainCreateInfoKHR);
   case VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV: return sizeof(VkSwapchainLatencyCreateInfoNV); // DXVK's, on NVIDIA
   case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_BARRIER_CREATE_INFO_NV: return sizeof(VkSwapchainPresentBarrierCreateInfoNV);
   default: return 0;
   }
}

// False when what's ahead of it can't be copied
bool RemoveStructure(Request& request, VkStructureType type)
{
   const auto* const first = static_cast<const VkBaseInStructure*>(request.info.pNext);
   const VkBaseInStructure* removed = first;
   while (removed && removed->sType != type)
      removed = removed->pNext;
   if (!removed)
      return true;
   for (const VkBaseInStructure* structure = first; structure != removed; structure = structure->pNext)
   {
      if (GetSize(structure->sType) == 0)
         return false;
   }
   const void** next = &request.info.pNext;
   for (const VkBaseInStructure* structure = first; structure != removed; structure = structure->pNext)
   {
      Request::Structure& copy = request.chain.emplace_back();
      std::memcpy(&copy, structure, GetSize(structure->sType));
      *next = &copy.base;
      next = reinterpret_cast<const void**>(&copy.base.pNext);
   }
   *next = removed->pNext;
   return true;
}

const VkSwapchainLatencyCreateInfoNV* FindLatencyMode(const VkSwapchainCreateInfoKHR& info)
{
   return Utils::Vulkan::FindInChain<VkSwapchainLatencyCreateInfoNV>(info.pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV);
}

void AddLatencyMode(Request& request)
{
   const VkSwapchainLatencyCreateInfoNV* const game = FindLatencyMode(request.info);
   // The game's can be there, turned off
   if ((game && game->latencyModeEnable) || !RemoveStructure(request, VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV))
      return;
   request.latency = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, .pNext = request.info.pNext, .latencyModeEnable = VK_TRUE};
   request.info.pNext = &request.latency;
}

void ReplaceExclusive(Request& request)
{
   if (!AsksExclusive(request.info))
      return;
   request.exclusive_replaced = RemoveStructure(request, VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT) &&
      RemoveStructure(request, VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT);
   if (request.exclusive_replaced)
      Log::Info("Swapchain: the game's exclusive fullscreen is replaced with a borderless window");
   else
      Log::Warning("Swapchain: the game keeps its exclusive fullscreen, its swapchain has an extension Luma doesn't know");
}

#if DEVELOPMENT
// Development.Swapchain.Scale: a managed request of another size than the window, which the display stretches
void ScaleRequest(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, Request& request)
{
   const float scale = GetScale();
   if (scale == 1.f)
      return;
   const auto refuse = [](std::string_view reason) { Log::Warning("Swapchain: it keeps the game's size, {}", reason); };
   if (!dispatch.creation.present_scaling)
      return refuse(StartsScaled() ? "the device has no VK_EXT_swapchain_maintenance1" : "the scale was 1 when the game started");
   if (dispatch.frame_generation)
      return refuse("Luma's own swapchain, or frame generation's, has the window's");
   if (Utils::Vulkan::FindInChain<VkSwapchainPresentScalingCreateInfoEXT>(request.info.pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT))
      return refuse("the game scales it");
   VkSurfacePresentScalingCapabilitiesEXT scaling = {.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT};
   VkSurfaceCapabilities2KHR capabilities = {.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, .pNext = &scaling};
   const VkSurfacePresentModeEXT mode = {.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT, .presentMode = game.presentMode};
   const VkPhysicalDeviceSurfaceInfo2KHR surface = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, .pNext = &mode, .surface = game.surface};
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   Hooks::Scope::Guard scope;
   if (!instance || !instance->get_physical_device_surface_capabilities2 ||
      instance->get_physical_device_surface_capabilities2(dispatch.physical_device, &surface, &capabilities) != VK_SUCCESS ||
      !(scaling.supportedPresentScaling & VK_PRESENT_SCALING_STRETCH_BIT_EXT))
      return refuse("the surface doesn't stretch");
   request.info.imageExtent = ScaleExtent(game.imageExtent, scale, scaling.minScaledImageExtent, scaling.maxScaledImageExtent);
   request.scaling = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT, .pNext = request.info.pNext, .scalingBehavior = VK_PRESENT_SCALING_STRETCH_BIT_EXT};
   request.info.pNext = &request.scaling;
}
#endif

System::Display::Info QueryDisplay(HWND window, bool wants_hdr)
{
   Hooks::Scope::Guard scope;
   System::Display::Info display = System::Display::Query(window);
   if (wants_hdr && display.hdr_supported && !display.hdr_enabled)
   {
      Log::Info("Swapchain: turning Windows HDR on for the HDR output picked: {}", System::Display::SetHdrEnabled(window, true) ? "done" : "failed");
      display = System::Display::Query(window);
   }
   return display;
}

void SetHdrMetadata(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const System::Display::Info& display)
{
   if (!dispatch.functions.SetHdrMetadataEXT || !SetsHdrMetadata())
      return;
   // BT.2020 primaries and a D65 white point
   const VkHdrMetadataEXT metadata = {
      .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
      .displayPrimaryRed = {0.708f, 0.292f},
      .displayPrimaryGreen = {0.170f, 0.797f},
      .displayPrimaryBlue = {0.131f, 0.046f},
      .whitePoint = {0.3127f, 0.3290f},
      .maxLuminance = display.peak_nits,
      .minLuminance = display.min_nits,
      .maxContentLightLevel = display.peak_nits,
      .maxFrameAverageLightLevel = display.max_full_frame_nits,
   };
   Hooks::Scope::Guard scope;
   dispatch.functions.SetHdrMetadataEXT(dispatch.device, 1, &swapchain, &metadata);
}

bool CreateGameImage(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info, const VkPhysicalDeviceMemoryProperties& properties, Mirror& mirror)
{
   VkImageFormatListCreateInfo formats = {};
   VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = info.imageFormat,
      .extent = {info.imageExtent.width, info.imageExtent.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = info.imageUsage,
      .sharingMode = info.imageSharingMode,
      .queueFamilyIndexCount = info.queueFamilyIndexCount,
      .pQueueFamilyIndices = info.pQueueFamilyIndices,
   };
   if (info.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
   {
      // As VK_KHR_swapchain_mutable_format makes them: a usage only has to work with one of the formats
      image_info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
      if (const auto* list = Utils::Vulkan::FindInChain<VkImageFormatListCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO))
      {
         formats = *list;
         formats.pNext = nullptr;
         image_info.pNext = &formats;
      }
   }
   VkImage image = VK_NULL_HANDLE;
   if (dispatch.functions.CreateImage(dispatch.device, &image_info, nullptr, &image) != VK_SUCCESS)
      return false;
   mirror.images.push_back(image);
   VkMemoryRequirements requirements = {};
   dispatch.functions.GetImageMemoryRequirements(dispatch.device, image, &requirements);
   const std::optional<uint32_t> type = Utils::Vulkan::FindMemoryType(properties, requirements.memoryTypeBits, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0});
   if (!type)
      return false;
   const VkMemoryAllocateInfo memory_info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = *type};
   VkDeviceMemory memory = VK_NULL_HANDLE;
   if (dispatch.functions.AllocateMemory(dispatch.device, &memory_info, nullptr, &memory) != VK_SUCCESS)
      return false;
   mirror.memories.push_back(memory);
   return dispatch.functions.BindImageMemory(dispatch.device, image, memory, 0) == VK_SUCCESS;
}

// At present: the display's changes, and SDR from the shaders where the swapchain would have to change for it
void FollowOutputMode(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, Mirror& mirror)
{
   bool changed = false;
   const HMONITOR monitor = MonitorFromWindow(mirror.window, MONITOR_DEFAULTTONEAREST);
   if (System::Display::HasChanged(mirror.display) || monitor != mirror.display.monitor)
   {
      const System::Display::Info display = QueryDisplay(mirror.window, false);
      changed = HasDisplayChanged(mirror.display, display);
      mirror.display = display;
      if (changed)
      {
         LogDisplay(display);
         if (mirror.output == OutputMode::Hdr10)
            SetHdrMetadata(dispatch, swapchain, display);
      }
   }
   const bool game_hdr = GameRequestsHdr(mirror.game_color_space);
   const bool requests_hdr = RequestsHdr(game_hdr);
   if (requests_hdr && !mirror.hdr_requested && mirror.display.hdr_supported && !mirror.display.hdr_enabled)
   {
      mirror.display = QueryDisplay(mirror.window, true);
      changed = true;
   }
   mirror.hdr_requested = requests_hdr;
   const OutputMode desired = GetOutputMode(mirror.display.hdr_enabled, game_hdr);
   if (desired == mirror.output)
   {
      mirror.pending_logged.reset();
      mirror.asks_replacement = false;
   }
   else if (mirror.pending_logged != desired)
   {
      mirror.pending_logged = desired;
      const std::optional<Output> next = FindOutput(dispatch, mirror.surface, desired, mirror.game_format);
      mirror.asks_replacement = next && next->mode != mirror.output;
      if (mirror.asks_replacement)
         Log::Info("Swapchain: presents {} until the game's next swapchain, which it's asked for now, {} then", GetName(mirror.output), GetName(next->mode));
   }
   const bool shader_sdr = desired == OutputMode::Sdr && mirror.output != OutputMode::Sdr;
   changed |= std::exchange(mirror.shader_sdr, shader_sdr) != shader_sdr;
   if (applied_mirror.exchange(&mirror) != &mirror || changed)
      Display::DisplayMode::ApplyOutputMode(mirror.output != OutputMode::Sdr, mirror.display, mirror.window, shader_sdr, !changed);
}

void MakeOutputRequest(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, HWND window, Request& request)
{
   request.info = game;
   if (!ManagesOutput(GetMode()))
      return;
   const auto refuse = [&](std::string_view reason) {
      Log::Warning("Swapchain: the game presents by itself, {}", reason);
      request.info = game;
   };
   if (!dispatch.creation.HasGraphics())
      return refuse("its device has no graphics queue");
   if (game.imageArrayLayers != 1 || (game.flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR))
      return refuse("its images are stereo or protected");
   // The list of the views' formats is the game's images', not the real ones'
   if (!RemoveStructure(request, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO))
      return refuse("its swapchain has an extension Luma doesn't know");
   request.info.flags &= ~VkSwapchainCreateFlagsKHR(VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR);
   request.info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

   const bool game_hdr = GameRequestsHdr(game.imageColorSpace);
   request.display = QueryDisplay(window, RequestsHdr(game_hdr));
   LogDisplay(request.display);
   const std::optional<Output> output = FindOutput(dispatch, game.surface, GetOutputMode(request.display.hdr_enabled, game_hdr), game.imageFormat);
   if (!output)
      return refuse("the surface has no format Luma can present");
   request.info.imageFormat = output->format.format;
   request.info.imageColorSpace = output->format.colorSpace;
   request.output = output->mode;
   request.managed = true;
#if DEVELOPMENT
   ScaleRequest(dispatch, game, request);
#endif
}
} // namespace

bool AsksExclusive(const VkSwapchainCreateInfoKHR& info)
{
   const auto* const exclusive = Utils::Vulkan::FindInChain<VkSurfaceFullScreenExclusiveInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT);
   return exclusive && (exclusive->fullScreenExclusive == VK_FULL_SCREEN_EXCLUSIVE_ALLOWED_EXT || exclusive->fullScreenExclusive == VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT);
}

void MakeRequest(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, HWND window, bool windowed, Request& request)
{
   MakeOutputRequest(dispatch, game, window, request);
   if (windowed || IsBorderless() || dispatch.frame_generation)
      ReplaceExclusive(request);
   if (dispatch.creation.low_latency && Effects::LowLatency::IsNeeded())
      AddLatencyMode(request);
}

void FallBackToSdr(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, Request& request, VkSwapchainCreateInfoKHR& used)
{
   if (!request.managed || request.output == OutputMode::Sdr || !Effects::FG::Vulkan::LosesHdr(dispatch))
      return;
   const std::optional<Output> output = FindOutput(dispatch, game.surface, OutputMode::Sdr, game.imageFormat);
   if (!output)
      return;
   Log::Warning("Swapchain: presents SDR, NVIDIA's driver breaks HDR in the swapchains of DXVK");
   request.output = output->mode;
   used.imageFormat = request.info.imageFormat = output->format.format;
   used.imageColorSpace = request.info.imageColorSpace = output->format.colorSpace;
}

bool HasLatencyMode(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info)
{
   const VkSwapchainLatencyCreateInfoNV* const mode = FindLatencyMode(info);
   return dispatch.creation.low_latency && mode && mode->latencyModeEnable;
}

VkSwapchainCreateInfoKHR GetGameImagesInfo(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game)
{
   VkSwapchainCreateInfoKHR info = game;
   info.imageUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
#if DEVELOPMENT
   // For the readbacks: every format composition samples can be copied from
   if (dispatch.objects)
      info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#endif
   if (Resources::Upgrade::Vulkan::HasUpgrades(dispatch))
      info.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT; // A pass may resolve an upgraded image to it, in another format
   info.imageFormat = Resources::Upgrade::Vulkan::GetSwapchainFormat(dispatch, game);
   // Every view then gets the upgraded format
   if (info.imageFormat != game.imageFormat)
      info.flags &= ~VkSwapchainCreateFlagsKHR(VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR);
   return info;
}

bool AddMirror(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& game, const Request& request, HWND window,
   std::span<const VkImage> real_images)
{
   Hooks::Scope::Guard scope;
   auto mirror = std::make_shared<Mirror>();
   mirror->device = dispatch.device;
   mirror->destroy_image = dispatch.functions.DestroyImage;
   mirror->free_memory = dispatch.functions.FreeMemory;
   mirror->surface = game.surface;
   mirror->window = window;
   mirror->game_size = game.imageExtent;
   mirror->source_scale = {float(game.imageExtent.width) / float(std::max(request.info.imageExtent.width, 1u)),
      float(game.imageExtent.height) / float(std::max(request.info.imageExtent.height, 1u))};
   mirror->game_format = game.imageFormat;
   mirror->game_color_space = game.imageColorSpace;
   mirror->output = request.output;
   mirror->display = request.display;
   mirror->hdr_requested = RequestsHdr(GameRequestsHdr(mirror->game_color_space));
   if (const OutputMode desired = GetOutputMode(mirror->display.hdr_enabled, GameRequestsHdr(mirror->game_color_space)); desired != mirror->output)
      mirror->pending_logged = desired; // The surface can't present it, which is in the log
   mirror->upgrades = dispatch.upgrades;

   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (!instance || !instance->get_physical_device_memory_properties)
      return false;
   VkPhysicalDeviceMemoryProperties properties = {};
   instance->get_physical_device_memory_properties(dispatch.physical_device, &properties);
   const VkSwapchainCreateInfoKHR info = GetGameImagesInfo(dispatch, game);
   for (size_t i = 0; i < real_images.size(); i++)
   {
      if (!CreateGameImage(dispatch, info, properties, *mirror))
      {
         Log::Error("Swapchain: the game's image {} couldn't be created ({}x{}, format {})", i, game.imageExtent.width, game.imageExtent.height, uint32_t(info.imageFormat));
         return false;
      }
      Resources::Upgrade::Vulkan::AddSwapchainImage(dispatch, mirror->images.back(), game, info.imageFormat, info.imageUsage);
   }
   std::expected<std::unique_ptr<Display::Composition::Vulkan::Renderer>, std::string> renderer = Display::Composition::Vulkan::Renderer::Create(dispatch,
      {.sources = mirror->images, .source_format = info.imageFormat, .extended_usage = (info.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0, .targets = real_images, .target_format = request.info.imageFormat, .target_layout = Effects::FG::Vulkan::GetPresentLayout(dispatch, swapchain), .extent = request.info.imageExtent});
   if (!renderer)
   {
      Log::Error("Swapchain: display composition couldn't be created, {}", renderer.error());
      return false;
   }
   mirror->renderer = std::move(*renderer);
   if (request.output == OutputMode::Hdr10)
      SetHdrMetadata(dispatch, swapchain, request.display);
   Log::Info("Swapchain: Mirror, the game draws to format {}{} (color space {}), {} presents {} (format {})", uint32_t(game.imageFormat), info.imageFormat != game.imageFormat ? std::format(" upgraded to {}", uint32_t(info.imageFormat)) : std::string(), uint32_t(game.imageColorSpace),
      reinterpret_cast<const void*>(swapchain), GetName(request.output), uint32_t(request.info.imageFormat));
   std::scoped_lock lock(mirrors_mutex);
   mirrors.insert_or_assign({dispatch.device, swapchain}, std::move(mirror));
   return true;
}

bool WaitForMirror(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns)
{
   const std::shared_ptr<const Mirror> mirror = FindMirror(device, swapchain);
   return !mirror || !mirror->renderer || mirror->renderer->WaitForWork(timeout_ns);
}

void RemoveMirror(VkDevice device, VkSwapchainKHR swapchain)
{
   {
      std::scoped_lock lock(status_mutex);
      if (status && status->swapchain.device == device && status->swapchain.swapchain == swapchain)
         status.reset();
   }
   // Destroyed after the lock
   const auto removed = [&] {
      std::scoped_lock lock(mirrors_mutex);
      return mirrors.extract({device, swapchain});
   }();
}

std::shared_ptr<const void> RetireMirror(VkDevice device, VkSwapchainKHR swapchain)
{
   std::shared_ptr<Mirror> mirror = FindMirror(device, swapchain);
   if (mirror)
      mirror->renderer.reset();
   RemoveMirror(device, swapchain);
   return mirror;
}

void RemoveMirrors(VkDevice device)
{
   {
      std::scoped_lock lock(status_mutex);
      if (status && status->swapchain.device == device)
         status.reset();
   }
   std::scoped_lock lock(mirrors_mutex);
   std::erase_if(mirrors, [device](const auto& mirror) { return mirror.first.first == device; });
}

bool HasMirrors()
{
   std::scoped_lock lock(mirrors_mutex);
   return !mirrors.empty();
}

bool HasMirror(VkDevice device, VkSwapchainKHR swapchain)
{
   return FindMirror(device, swapchain) != nullptr;
}

std::vector<VkImage> GetGameImages(VkDevice device, VkSwapchainKHR swapchain)
{
   const std::shared_ptr<const Mirror> mirror = FindMirror(device, swapchain);
   return mirror ? mirror->images : std::vector<VkImage>();
}

bool ApplyOutputMode(VkDevice device, VkSwapchainKHR swapchain)
{
   const std::shared_ptr<const Mirror> mirror = FindMirror(device, swapchain);
   applied_mirror = mirror.get();
   if (!mirror)
      return false;
   Display::DisplayMode::ApplyOutputMode(mirror->output != OutputMode::Sdr, mirror->display, mirror->window, mirror->shader_sdr);
   return true;
}

VkSemaphore Compose(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, VkQueue queue, uint32_t image_index, std::span<const VkSemaphore> wait_semaphores)
{
   const std::shared_ptr<Mirror> mirror = FindMirror(dispatch.device, swapchain);
   if (!mirror)
      return VK_NULL_HANDLE;
   FollowOutputMode(dispatch, swapchain, *mirror);
   using Display::Composition::Encoding;
   constexpr auto GET_ENCODING = [](OutputMode output) {
      switch (output)
      {
      case OutputMode::Hdr10: return Encoding::Pq;
      case OutputMode::ScRgb: return Encoding::Linear;
      default: return Encoding::Srgb;
      }
   };
   const std::optional<Display::Composition::Pass> pass = Display::Composition::Plan({
      .encoding = GET_ENCODING(mirror->output),
      .game_linear = IsSrgb(mirror->game_format) || mirror->game_color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT,
      .game_pq = IsPq(mirror->game_color_space),
      .always = true,
#if DEVELOPMENT
      .debug_draw_active = Trace::DebugDraw::IsActive(),
#endif
      .source_scale = mirror->source_scale,
   });
   Display::Composition::Vulkan::Hudless hudless = {.source = Effects::FG::Vulkan::FindHudless(dispatch, swapchain)};
   const VkSemaphore composed = pass ? mirror->renderer->Compose(dispatch, queue, image_index, *pass, wait_semaphores, hudless) : VK_NULL_HANDLE;
   if (composed != VK_NULL_HANDLE && hudless.composed)
      Effects::FG::Vulkan::SetComposedHudless(dispatch, hudless.composed);
   if (composed == VK_NULL_HANDLE && !std::exchange(mirror->failed_logged, true))
      Log::Error("Swapchain: the game's image couldn't be composed, nothing is shown");
   return composed != VK_NULL_HANDLE ? composed : mirror->renderer->Prepare(dispatch, queue, image_index, wait_semaphores);
}

VkSemaphore PrepareUncomposed(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, VkQueue queue, uint32_t image_index, std::span<const VkSemaphore> wait_semaphores)
{
   const std::shared_ptr<const Mirror> mirror = FindMirror(dispatch.device, swapchain);
   return mirror ? mirror->renderer->Prepare(dispatch, queue, image_index, wait_semaphores) : VK_NULL_HANDLE;
}

VkResult AskForReplacement(VkDevice device, const VkPresentInfoKHR& present, VkResult result)
{
   if (result < VK_SUCCESS)
      return result;
   for (uint32_t i = 0; i < present.swapchainCount; i++)
   {
      const std::shared_ptr<Mirror> mirror = FindMirror(device, present.pSwapchains[i]);
      if (!mirror || !std::exchange(mirror->asks_replacement, false))
         continue;
      if (present.pResults)
         present.pResults[i] = VK_ERROR_OUT_OF_DATE_KHR;
      result = VK_ERROR_OUT_OF_DATE_KHR;
   }
   return result;
}

void RecordStatus(const SwapchainInfo& swapchain, bool composed)
{
   Status next = {.swapchain = swapchain, .game_size = {swapchain.width, swapchain.height}, .composed = composed, .game_format = swapchain.format, .game_color_space = swapchain.color_space};
   if (const std::shared_ptr<const Mirror> mirror = FindMirror(swapchain.device, swapchain.swapchain))
   {
      next.mirror = true;
      next.game_size = mirror->game_size;
      next.output = mirror->output;
      next.game_format = mirror->game_format;
      next.game_color_space = mirror->game_color_space;
      next.display = mirror->display;
   }
   else if (GameRequestsHdr(swapchain.color_space))
      next.output = IsPq(swapchain.color_space) ? OutputMode::Hdr10 : OutputMode::ScRgb;
   std::scoped_lock lock(status_mutex);
   status = next;
}

std::optional<Status> GetStatus()
{
   std::optional<Status> found;
   {
      std::scoped_lock lock(status_mutex);
      found = status;
   }
   // Nothing follows the display of a swapchain the game presents by itself
   if (found && !found->mirror)
      found->display = QueryDisplay(found->swapchain.window, false);
   return found;
}
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
