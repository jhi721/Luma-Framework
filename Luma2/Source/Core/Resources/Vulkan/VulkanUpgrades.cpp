#include "Resources/Vulkan/VulkanUpgrades.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <expected>
#include <format>
#include <string_view>
#include <utility>

#include "Display/Swapchain.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace {
using Utils::Format::Vulkan::IsSrgb;

constexpr VkFormat UPGRADED_COLOR = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr uint32_t UNKNOWN_STORAGE_FORMAT = 0; // SpvImageFormatUnknown

// Changes when a command buffer is freed: the threads' cached one is found again
std::atomic<uint64_t> recordings_generation = 1;

// What tells the images the game describes apart, but for the contents of their extensions
std::vector<uint32_t> GetKind(const VkImageCreateInfo& info)
{
   std::vector<uint32_t> kind = {info.flags, uint32_t(info.imageType), uint32_t(info.format), info.extent.width, info.extent.height, info.extent.depth, info.mipLevels, info.arrayLayers, uint32_t(info.samples),
      uint32_t(info.tiling), info.usage, uint32_t(info.sharingMode)};
   for (const auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next; next = next->pNext)
      kind.push_back(uint32_t(next->sType));
   return kind;
}

bool IsInteger(VkFormat format)
{
   // Those of the classes an upgradable image can have views of
   switch (format)
   {
   case VK_FORMAT_R8G8B8A8_UINT:
   case VK_FORMAT_R8G8B8A8_SINT:
   case VK_FORMAT_B8G8R8A8_UINT:
   case VK_FORMAT_B8G8R8A8_SINT:
   case VK_FORMAT_A8B8G8R8_UINT_PACK32:
   case VK_FORMAT_A8B8G8R8_SINT_PACK32:
   case VK_FORMAT_A2B10G10R10_UINT_PACK32:
   case VK_FORMAT_A2B10G10R10_SINT_PACK32:
   case VK_FORMAT_A2R10G10B10_UINT_PACK32:
   case VK_FORMAT_A2R10G10B10_SINT_PACK32:
   case VK_FORMAT_R16G16_UINT:
   case VK_FORMAT_R16G16_SINT:
   case VK_FORMAT_R32_UINT:
   case VK_FORMAT_R32_SINT:
   case VK_FORMAT_R16_UINT:
   case VK_FORMAT_R16_SINT:
   case VK_FORMAT_R8G8_UINT:
   case VK_FORMAT_R8G8_SINT:
   case VK_FORMAT_R8_UINT:
   case VK_FORMAT_R8_SINT:
   case VK_FORMAT_R16G16B16A16_UINT:
   case VK_FORMAT_R16G16B16A16_SINT:
   case VK_FORMAT_R32G32_UINT:
   case VK_FORMAT_R32G32_SINT: return true;
   default: return false;
   }
}

// Why the views the game may make of its image don't all work on an upgraded one, empty when they do. A float image keeps linear values for
// an sRGB format, and the code values for the others: it can't give both (Rules::srgb_views).
std::string_view CheckViews(VkFormat format, const VkImageFormatListCreateInfo* list)
{
   for (uint32_t i = 0; list && i < list->viewFormatCount; i++)
   {
      if (IsInteger(list->pViewFormats[i]))
         return "it can have integer views";
      if (!GetRules().srgb_views && IsSrgb(list->pViewFormats[i]) != IsSrgb(format))
         return "it can have both sRGB views and others";
   }
   return {};
}

// SpvImageFormat of a storage image's shader declaration, UNKNOWN_STORAGE_FORMAT for a format it can't name
uint32_t GetStorageFormat(DXGI_FORMAT format)
{
   switch (format)
   {
   case DXGI_FORMAT_R16G16_FLOAT: return 7;
   case DXGI_FORMAT_R8G8B8A8_TYPELESS:
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   // Shaders write BGRA images through the same declaration
   case DXGI_FORMAT_B8G8R8A8_TYPELESS:
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 4;
   case DXGI_FORMAT_R8G8B8A8_SNORM: return 5;
   case DXGI_FORMAT_R11G11B10_FLOAT: return 8;
   case DXGI_FORMAT_R16_FLOAT: return 9;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS:
   case DXGI_FORMAT_R16G16B16A16_UNORM: return 10;
   case DXGI_FORMAT_R10G10B10A2_TYPELESS:
   case DXGI_FORMAT_R10G10B10A2_UNORM: return 11;
   case DXGI_FORMAT_R16G16_UNORM: return 12;
   case DXGI_FORMAT_R8G8_UNORM: return 13;
   case DXGI_FORMAT_R16_UNORM: return 14;
   case DXGI_FORMAT_R8_UNORM: return 15;
   case DXGI_FORMAT_R16G16B16A16_SNORM: return 16;
   case DXGI_FORMAT_R16G16_SNORM: return 17;
   case DXGI_FORMAT_R8G8_SNORM: return 18;
   case DXGI_FORMAT_R16_SNORM: return 19;
   case DXGI_FORMAT_R8_SNORM: return 20;
   default: return UNKNOWN_STORAGE_FORMAT;
   }
}

TextureInfo Describe(const VkImageCreateInfo& info)
{
   const bool volume = info.imageType == VK_IMAGE_TYPE_3D;
   return {
      .dimension = info.imageType == VK_IMAGE_TYPE_1D ? Dimension::Texture1D : (volume ? Dimension::Texture3D : Dimension::Texture2D),
      .width = info.extent.width,
      .height = info.extent.height,
      .depth_or_layers = volume ? info.extent.depth : info.arrayLayers,
      .levels = info.mipLevels,
      .samples = uint32_t(info.samples),
      .format = Utils::Format::Vulkan::ToDXGI(info.format),
      .render_target = (info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0,
      .unordered_access = (info.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0,
      .depth_stencil = (info.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0,
      .shader_resource = (info.usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) != 0,
      .cube = (info.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0,
      .gpu_only = info.tiling != VK_IMAGE_TILING_LINEAR,
   };
}

// In place, to the only color format there is
UpgradeInfo MakeUpgrade(const TextureInfo& game)
{
   UpgradeInfo upgrade = {.game = game, .upgraded = game, .method = Method::InPlace};
   upgrade.upgraded.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
   return upgrade;
}

// DXVK makes its swapchain after a D3D9 game's targets, at the first present and at the one after a reset. It will have the size of its window.
FrameState GetState(const DeviceDispatch& dispatch)
{
   FrameState frame = GetFrameState(dispatch.device);
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   const HWND window = instance && instance->is_dxvk ? Hooks::Vulkan::GetLastSurfaceWindow() : nullptr;
   RECT client = {};
   if (!window || !GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
      return frame;
   frame.render = frame.output = {uint32_t(client.right), uint32_t(client.bottom)};
   MONITORINFO monitor = {.cbSize = sizeof(monitor)};
   if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
      frame.display = {uint32_t(monitor.rcMonitor.right - monitor.rcMonitor.left), uint32_t(monitor.rcMonitor.bottom - monitor.rcMonitor.top)};
   return frame;
}

// What the image becomes if nothing stands against it
std::optional<UpgradeInfo> GetWanted(const DeviceDispatch& dispatch, const DeviceState& state, const VkImageCreateInfo& info)
{
   const TextureInfo game = Describe(info);
   const VkExtent2D swapchain = state.swapchain_size.load(std::memory_order_relaxed);
   // It resolves to the swapchain's image, which needs the same format
   if (Display::Swapchain::UpgradesBuffer() && info.samples > VK_SAMPLE_COUNT_1_BIT && game.render_target && info.format == state.swapchain_format.load(std::memory_order_relaxed) &&
      info.extent.width == swapchain.width && info.extent.height == swapchain.height)
      return MakeUpgrade(game);
   if (game.format == DXGI_FORMAT_UNKNOWN)
      return std::nullopt;
   return GetUpgradeInfo(game, GetState(dispatch), {.format_only = true});
}

VkFormat GetRealFormat(const VkImageCreateInfo& info, const TextureInfo& upgraded)
{
   if (!upgraded.depth_stencil)
      return UPGRADED_COLOR;
   return (Utils::Format::Vulkan::GetAspects(info.format) & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
}

// What a resolve between two formats needs, which a pass can't do itself
VkImageUsageFlags GetResolveUsage(const VkImageCreateInfo& info)
{
   if (!(info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
      return 0;
   return info.samples == VK_SAMPLE_COUNT_1_BIT ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
}

} // namespace

bool IsImageSupported(const DeviceDispatch& dispatch, const VkImageCreateInfo& info)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   VkImageFormatProperties properties = {};
   return instance && instance->get_physical_device_image_format_properties &&
      instance->get_physical_device_image_format_properties(dispatch.physical_device, info.format, info.imageType, info.tiling, info.usage, info.flags, &properties) ==
      VK_SUCCESS &&
      (properties.sampleCounts & info.samples) && info.mipLevels <= properties.maxMipLevels && info.arrayLayers <= properties.maxArrayLayers &&
      info.extent.width <= properties.maxExtent.width && info.extent.height <= properties.maxExtent.height && info.extent.depth <= properties.maxExtent.depth;
}

VkFormatFeatureFlags GetFeatures(const DeviceDispatch& dispatch, VkFormat format)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   VkFormatProperties properties = {};
   if (instance && instance->get_physical_device_format_properties)
      instance->get_physical_device_format_properties(dispatch.physical_device, format, &properties);
   return properties.optimalTilingFeatures;
}

namespace {

// The copies between the game's format and the upgraded one are blits, which depth has none of, and so are those between two sizes
bool CanConvert(const DeviceDispatch& dispatch, VkFormat format)
{
   constexpr VkFormatFeatureFlags NEEDED = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
   return (GetFeatures(dispatch, format) & NEEDED) == NEEDED;
}

std::shared_ptr<Image> MakeImage(VkImage handle, const VkImageCreateInfo& info, FormatPair format)
{
   auto image = std::make_shared<Image>();
   image->handle = handle;
   image->type = info.imageType;
   image->extent = image->game_extent = info.extent;
   image->layers = info.arrayLayers;
   image->samples = info.samples;
   image->format = format;
   image->flags = image->game_flags = info.flags;
   image->usage = info.usage;
   image->tiling = info.tiling;
   image->mips = info.mipLevels;
   return image;
}

void Add(const DeviceDispatch& dispatch, VkImage handle, const VkImageCreateInfo& info, FormatPair format, const TextureInfo& game, const TextureInfo& upgraded,
   VkImageUsageFlags game_usage, VkImageCreateFlags game_flags = 0, const Chains::Origin& origin = {}, bool scaled = false)
{
   const std::shared_ptr<Image> image = MakeImage(handle, info, format);
   image->upgraded = true;
   image->origin = origin;
   image->game_usage = game_usage;
   image->game_flags = game_flags;
   image->game_extent = {game.width, game.height, info.extent.depth};
   if (image->IsResized())
   {
      image->linear = !game.depth_stencil && (GetFeatures(dispatch, format.game) & GetFeatures(dispatch, format.real) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
      image->scaled = scaled;
      if (scaled)
         Scaling::CountScaledMirror(1);
      dispatch.upgrades->has_resized = true;
   }
   image->saved_bytes = int64_t(Mirrors::EstimateBytes(upgraded));
   Mirrors::CountInPlace(1, image->saved_bytes, image->IsResized());
   GetCounters().images++;
#if DEVELOPMENT
   Mirrors::AddInfo(image.get(), {.original = std::format("0x{:X}", ToId(handle)), .original_desc = game, .mirror_desc = upgraded, .origin = origin, .is_scaled = image->IsResized(), .frame = Shaders::GetFrame()});
#endif
   dispatch.upgrades->images.Add(handle, image);
   dispatch.upgrades->active = true;
}

void AddPlain(DeviceState& state, VkImage handle, const VkImageCreateInfo& info, VkImageUsageFlags game_usage, bool swapchain = false)
{
   const std::shared_ptr<Image> image = MakeImage(handle, info, {info.format, info.format});
   image->game_usage = game_usage;
   image->swapchain = swapchain;
   state.plain_images.Add(handle, image);
   state.has_plain_images = true;
}

} // namespace

TextureInfo Describe(const Image& image, VkFormat format)
{
   return Describe(VkImageCreateInfo{.flags = image.flags, .imageType = image.type, .format = format, .extent = image.extent, .mipLevels = image.mips, .arrayLayers = image.layers, .samples = image.samples, .tiling = image.tiling, .usage = image.usage});
}

Image::~Image()
{
   if (waits)
      GetCounters().waiting_images--;
   if (!upgraded)
      return;
   if (scaled)
      Scaling::CountScaledMirror(-1);
   Mirrors::CountInPlace(-1, -saved_bytes, IsResized());
   GetCounters().images--;
#if DEVELOPMENT
   Mirrors::RemoveInfo(this);
#endif
}

Counters& GetCounters()
{
   static Counters counters;
   return counters;
}

Stats GetStats()
{
   const Counters& counters = GetCounters();
   return {counters.images, counters.refused_images, counters.passes, counters.converted_copies, counters.unhandled_copies, counters.skipped_secondaries, counters.stale_secondaries,
      counters.patched_shaders, counters.waiting_images, GetLearnedCount()};
}

void LogOnce(DeviceState& state, std::string text)
{
   std::scoped_lock lock(state.logged_mutex);
   const auto [logged, added] = state.logged.insert(std::move(text));
   if (added)
      Log::Warning("Upgrades: {}", *logged);
}

DeviceState* GetActive(const DeviceDispatch& dispatch)
{
   return dispatch.upgrades && dispatch.upgrades->active.load(std::memory_order_acquire) ? dispatch.upgrades.get() : nullptr;
}

DeviceState* GetTracking(const DeviceDispatch& dispatch)
{
   DeviceState* active = GetActive(dispatch);
   return active || !dispatch.upgrades || !dispatch.upgrades->has_plain_images.load(std::memory_order_acquire) ? active : dispatch.upgrades.get();
}

std::shared_ptr<const ImageView> FindView(const DeviceState& state, VkImageView view)
{
   std::shared_ptr<const ImageView> found = view != VK_NULL_HANDLE ? state.views.Find(view) : nullptr;
   return found || view == VK_NULL_HANDLE ? found : state.plain_views.Find(view);
}

bool HasUpgrades(const DeviceDispatch& dispatch)
{
   return dispatch.upgrades && dispatch.upgrades->upgrades;
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = dispatch ? Hooks::Vulkan::FindInstance(dispatch->physical_device) : nullptr;
   bool needed = Mirrors::IsNeeded();
#if DEVELOPMENT
   needed |= dispatch && dispatch->objects; // The readbacks change usages
#endif
   if (!needed || !instance || !instance->get_physical_device_memory_properties || !instance->get_physical_device_queue_family_properties)
      return;
   auto state = std::make_shared<DeviceState>();
   state->device = device;
   state->functions = dispatch->functions;
   state->upgrades = Mirrors::IsNeeded();
   // Its Reset moves the window behind the game's back, and nothing in Vulkan tells the back buffer from other targets
   if (const uint32_t version = instance->engine_version; state->upgrades && instance->is_dxvk && version < VK_MAKE_API_VERSION(0, 2, 0, 0) && GetModuleHandleW(L"d3d9.dll"))
      Log::Warning("Upgrades: DXVK {}.{}.{} gives a D3D9 game's window its old size back when the game leaves exclusive fullscreen. If that has another aspect ratio than the "
                   "game's resolution, its render targets aren't upgraded, and HDR is clipped, until the game sets its resolution again. DXVK 2.0 and later don't do it.",
         VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), VK_API_VERSION_PATCH(version));
   state->storage_without_format = dispatch->creation.HasStorageWithoutFormat();
   instance->get_physical_device_memory_properties(dispatch->physical_device, &state->memory);
   for (const VkQueueFamilyProperties& family : instance->GetQueueFamilies(dispatch->physical_device))
      state->queue_families.push_back(family.queueFlags);

   const Rules& rules = GetRules();
   std::vector<DXGI_FORMAT> formats = rules.formats;
   if (Display::Swapchain::UpgradesBuffer())
      formats.insert(formats.end(), {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM});
   PrepareScaling(*state);
   PrepareSeeds(*state);
   for (const VkFormat format : GetLearnedFormats())
      formats.push_back(Utils::Format::Vulkan::ToDXGI(format));
   for (const DXGI_FORMAT format : formats)
   {
      if (const uint32_t storage = GetStorageFormat(format); storage != UNKNOWN_STORAGE_FORMAT && state->storage_without_format)
         state->storage_formats.push_back(storage);
   }
   if (Scaling::Vulkan::ResizesImages())
      Scaling::SetFixedAtCreation();
   dispatch->upgrades = std::move(state);
   Live::OnCreateDevice(device);
}

void OnDestroyDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->upgrades)
      return;
   Live::OnDestroyDevice(*dispatch);
   DeviceState& state = *dispatch->upgrades;
   // The threads' cached dispatch can outlive the device
   state.active = false;
   state.has_plain_images = false;
   DestroyPasses(state);
   {
      std::scoped_lock lock(state.recordings_mutex);
      for (const auto& [handle, recording] : state.recordings)
         ReleaseTemporaries(state, *recording);
      state.recordings.clear();
      state.pools.clear();
      recordings_generation++;
   }
   std::scoped_lock lock(state.temporaries_mutex);
   for (const Temporary& temporary : state.free_temporaries)
      DestroyTemporary(state, temporary);
   state.free_temporaries.clear();
   const auto all = [](const auto&) { return true; };
   state.views.RemoveIf(all);
   state.images.RemoveIf(all);
   state.plain_views.RemoveIf(all);
   state.plain_images.RemoveIf(all);
}

ImageRequest::ImageRequest(const DeviceDispatch& dispatch, const VkImageCreateInfo& game, bool upgrades) : info(game), game_format(game.format), game_extent(game.extent), game_usage(game.usage), game_flags(game.flags)
{
   if (!HasUpgrades(dispatch) || !Mirrors::AreUpgradesOn())
      return;
   if (upgrades)
      Upgrade(dispatch);
   if (!upgrade)
      PrepareResolves(dispatch);
}

void ImageRequest::PrepareResolves(const DeviceDispatch& dispatch)
{
   constexpr VkImageCreateFlags SHARED = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_ALIAS_BIT;
   const DeviceState& state = *dispatch.upgrades;
   if (!(info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || info.imageType != VK_IMAGE_TYPE_2D || info.tiling != VK_IMAGE_TILING_OPTIMAL)
      return;
   // Both sides of a resolve have one format in the game
   if (state.learned_usages == 0 && !std::ranges::contains(GetRules().formats, Utils::Format::Vulkan::ToDXGI(info.format)) && info.format != state.swapchain_format.load(std::memory_order_relaxed))
      return;
   VkImageCreateInfo resolvable = info;
   resolvable.usage |= GetResolveUsage(info);
   may_resolve = resolvable.usage == info.usage;
   if (may_resolve || (info.usage & (VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT)) || (info.flags & SHARED))
      return;
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      // The others can limit the usages
      if (chain->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO && chain->sType != VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_IMAGE_CREATE_INFO_NV && !Utils::Vulkan::IsSkippedForImages(chain->sType))
         return;
   }
   if (!IsImageSupported(dispatch, resolvable))
      return;
   info.usage = resolvable.usage;
   may_resolve = true;
}

std::optional<Math::uint2> ImageRequest::GetNewSize(const DeviceDispatch& dispatch, const VkImageCreateInfo& game)
{
   DeviceState& state = *dispatch.upgrades;
   if (!Scaling::Vulkan::ResizesImages() && !GetRules().custom_dimensions.empty())
      LogOnce(state, "images keep their size, the rules had none before the game made its pipelines");
   if (!Scaling::Vulkan::ResizesImages() || !Scaling::IsEnabled())
      return std::nullopt;
   const TextureInfo described = Describe(game);
   if (described.format == DXGI_FORMAT_UNKNOWN)
      return std::nullopt;
   TextureInfo wanted = described;
   // What a mirror would be, the image itself can't be all of it
   if (const std::optional<UpgradeInfo> resized =
          GetRules().custom_dimensions.empty() ? std::nullopt : GetUpgradeInfo(described, GetFrameState(dispatch.device), {.mirror = true});
      resized && resized->resized)
   {
      wanted = resized->upgraded;
      size_origin = {Chains::OriginKind::CustomDimensions};
   }
   else if (const std::optional<ScaledSize> scaled = state.scales ? FindScaledSize(dispatch, game) : std::nullopt)
   {
      wanted.width = scaled->size.x;
      wanted.height = scaled->size.y;
      size_origin = scaled->origin;
   }
   else
      return std::nullopt;
   if ((wanted.width == described.width && wanted.height == described.height && wanted.depth_or_layers == described.depth_or_layers && wanted.samples == described.samples) || KeepsSize(state, game))
      return std::nullopt;
   std::string_view reason;
   if (described.dimension != Dimension::Texture2D || wanted.depth_or_layers != described.depth_or_layers || wanted.samples != described.samples)
      reason = "only the width and the height of a 2D image can change";
   else if (game.mipLevels > uint32_t(std::bit_width(std::max(wanted.width, wanted.height))))
      reason = "it has more mips than the new one can have";
   else if (!CanConvert(dispatch, game.format))
      reason = "the device can't scale it for the game's copies";
   if (reason.empty())
      return Math::uint2{wanted.width, wanted.height};
   refused = true;
   KeepSize(state, game);
   LogOnce(state, std::format("a {}x{} image keeps its size, {}", game.extent.width, game.extent.height, reason));
   return std::nullopt;
}

void ImageRequest::Upgrade(const DeviceDispatch& dispatch)
{
   const VkImageCreateInfo game = info;
   DeviceState& state = *dispatch.upgrades;
   std::optional<UpgradeInfo> wanted = GetWanted(dispatch, state, game);
   const std::optional<Chains::Origin> learned = !wanted ? FindLearned(state, game) : std::nullopt;
   if (learned)
   {
      origin = *learned;
      wanted = origin.kind == Chains::OriginKind::Seed ? GetUpgradeInfo(Describe(game), GetState(dispatch), {.force_format = true, .format_only = true}) : MakeUpgrade(Describe(game));
   }
   std::optional<Math::uint2> size = GetNewSize(dispatch, game);
   if (!wanted && !size)
      return;
   const auto log_kept = [&](std::string_view reason) {
      refused = true;
      const std::string kept = wanted ? std::format("VkFormat {}", uint32_t(game.format)) : "its size";
      LogOnce(state, std::format("a {}x{} image keeps {}, {}", game.extent.width, game.extent.height, kept, reason));
   };
   const auto refuse = [&](std::string_view reason) {
      log_kept(reason);
      // The ones it's drawn with have to know
      if (size)
         KeepSize(state, game);
   };
   // It can still get its new size. False when there's none.
   const auto refuse_format = [&](std::string_view reason) {
      log_kept(reason);
      wanted.reset();
      origin = {};
      return size.has_value();
   };
   if (game.flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT))
      return refuse("it's sparse");
   if (game.flags & VK_IMAGE_CREATE_ALIAS_BIT)
      return refuse("its memory is also another image's");
   if (game.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT)
      return refuse("the CPU copies to it directly");
   if (wanted && (game.usage & VK_IMAGE_USAGE_STORAGE_BIT) && !state.storage_without_format &&
      !refuse_format("shaders write to it as a storage image, and the device doesn't let them without its format"))
      return;
   if (wanted && !wanted->upgraded.depth_stencil && !CanConvert(dispatch, game.format))
      return refuse("the device can't convert it for the game's copies");
   // The shaders are patched for the formats known when the device was made, those SPIR-V can declare
   if (wanted && (game.usage & VK_IMAGE_USAGE_STORAGE_BIT) && !std::ranges::contains(state.storage_formats, GetStorageFormat(wanted->game.format)) &&
      !refuse_format(learned ? "shaders write to it as a storage image, which they can't before the next start"
                             : "shaders write to it as a storage image, and Luma doesn't take its format out of them"))
      return;
   // The structures that can stay, copied: the ones between them can't
   const void* next = nullptr;
   const VkImageFormatListCreateInfo* list = nullptr;
   for (auto* chain = static_cast<const VkBaseInStructure*>(game.pNext); chain; chain = chain->pNext)
   {
      switch (chain->sType)
      {
      case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO: list = reinterpret_cast<const VkImageFormatListCreateInfo*>(chain); break;
      case VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO:
         stencil_usage = *reinterpret_cast<const VkImageStencilUsageCreateInfo*>(chain);
         stencil_usage.pNext = next;
         next = &stencil_usage;
         break;
      case VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_IMAGE_CREATE_INFO_NV:
         dedicated = *reinterpret_cast<const VkDedicatedAllocationImageCreateInfoNV*>(chain);
         dedicated.pNext = next;
         next = &dedicated;
         break;
      default:
         if (Utils::Vulkan::IsSkippedForImages(chain->sType))
            break;
         return refuse(std::format("it has an extension Luma can't upgrade it with (VkStructureType {})", uint32_t(chain->sType)));
      }
   }
   if (const std::string_view reason = wanted ? CheckViews(game.format, list) : std::string_view(); !reason.empty() && !refuse_format(reason))
      return;
   VkImageCreateInfo upgraded = game;
   if (wanted)
   {
      upgraded.format = GetRealFormat(game, wanted->upgraded);
      // Every view gets the image's format
      upgraded.flags &= ~VkImageCreateFlags(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT);
   }
   else if (list)
   {
      formats = *list;
      formats.pNext = next;
      next = &formats;
   }
   upgraded.pNext = next;
   const auto fit = [&] {
      VkImageCreateInfo resolvable = upgraded;
      resolvable.usage = (upgraded.usage & ~VkImageUsageFlags(VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)) | GetResolveUsage(upgraded);
      if (GetResolveUsage(upgraded) == 0 || !IsImageSupported(dispatch, resolvable))
         return IsImageSupported(dispatch, upgraded);
      upgraded = resolvable;
      return true;
   };
   if (size)
   {
      upgraded.extent = {size->x, size->y, 1};
      if (!fit())
      {
         refused = true;
         LogOnce(state, std::format("a {}x{} image keeps its size, the device can't make it in {}x{}", game.extent.width, game.extent.height, size->x, size->y));
         KeepSize(state, game);
         size.reset();
         upgraded.extent = game.extent;
      }
   }
   if (!size)
   {
      if (!wanted)
         return;
      if (!fit())
         return refuse("the device can't make it in the upgraded format");
   }
   info = upgraded;
   upgrade = wanted ? *wanted : UpgradeInfo{.game = Describe(game), .upgraded = Describe(game), .method = Method::InPlace};
   if (!size)
      return;
   upgrade->upgraded.width = size->x;
   upgrade->upgraded.height = size->y;
   upgrade->resized = true;
   if (origin.kind == Chains::OriginKind::Rule)
      origin = size_origin;
   if (game.usage & VK_IMAGE_USAGE_STORAGE_BIT)
      LogOnce(state, std::format("a {}x{} image shaders can write to as a storage image is resized: their dispatches stay as large as the game makes them", game.extent.width, game.extent.height));
}

void OnTellRequirements(const DeviceDispatch& dispatch, const VkDeviceImageMemoryRequirements& game, const VkMemoryRequirements& told)
{
   // The planes of a disjoint one have memory of their own, and none is upgraded
   if (!HasUpgrades(dispatch) || (game.pCreateInfo->flags & VK_IMAGE_CREATE_DISJOINT_BIT))
      return;
   constexpr size_t MAX_KINDS = 4096; // A game that makes images of ever new sizes
   DeviceState& state = *dispatch.upgrades;
   std::scoped_lock lock(state.told_mutex);
   if (state.told_requirements.size() >= MAX_KINDS)
      state.told_requirements.clear();
   state.told_requirements[GetKind(*game.pCreateInfo)] = told;
}

bool FitsToldRequirements(const DeviceDispatch& dispatch, const VkImageCreateInfo& game, const VkImageCreateInfo& made)
{
   if (!HasUpgrades(dispatch) || !dispatch.functions.GetDeviceImageMemoryRequirements)
      return true;
   DeviceState& state = *dispatch.upgrades;
   VkMemoryRequirements told;
   {
      std::scoped_lock lock(state.told_mutex);
      const auto it = state.told_requirements.find(GetKind(game));
      if (it == state.told_requirements.end())
         return true;
      told = it->second;
   }
   const VkDeviceImageMemoryRequirements info = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &made};
   VkMemoryRequirements2 needed = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
   Hooks::Scope::Guard scope;
   dispatch.functions.GetDeviceImageMemoryRequirements(dispatch.device, &info, &needed);
   const VkMemoryRequirements& needs = needed.memoryRequirements;
   if (needs.size <= told.size && needs.alignment <= told.alignment && (told.memoryTypeBits & ~needs.memoryTypeBits) == 0)
      return true;
   LogOnce(state, "an image keeps its format and size, the game asked for its memory before the upgrades wanted another one");
   return false;
}

void AddImage(const DeviceDispatch& dispatch, VkImage image, const ImageRequest& request, VkImageUsageFlags usage)
{
   if (!dispatch.upgrades)
      return;
   if (request.IsRefused())
      GetCounters().refused_images++;
   VkImageCreateInfo info = request.Get();
   info.usage = usage;
   if (!request.GetUpgrade())
   {
      if (request.MayResolve() || usage != request.GetGameUsage() || MayLearn(*dispatch.upgrades, info.format, request.GetGameUsage()))
         AddPlain(*dispatch.upgrades, image, info, request.GetGameUsage());
      return;
   }
   Add(dispatch, image, info, {request.GetGameFormat(), info.format}, request.GetUpgrade()->game, request.GetUpgrade()->upgraded, request.GetGameUsage(), request.GetGameFlags(), request.GetOrigin(),
      request.IsScaled());
   if (request.GetOrigin().kind == Chains::OriginKind::DirectChain)
      Chains::CountDirectPropagation();
   else if (request.GetOrigin().kind == Chains::OriginKind::IndirectChain)
      Chains::CountIndirectPropagation();
}

VkFormat GetSwapchainFormat(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game)
{
   if (!HasUpgrades(dispatch) || !Display::Swapchain::UpgradesBuffer() || !Mirrors::AreUpgradesOn() || game.imageFormat == UPGRADED_COLOR)
      return game.imageFormat;
   DeviceState& state = *dispatch.upgrades;
   const VkImageFormatListCreateInfo* list = nullptr;
   if (game.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
      list = Utils::Vulkan::FindInChain<VkImageFormatListCreateInfo>(game.pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
   std::string_view reason = CheckViews(game.imageFormat, list);
   if (reason.empty() && (game.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) && !state.storage_without_format)
      reason = "shaders write to it as a storage image, and the device doesn't let them without its format";
   if (reason.empty())
      return UPGRADED_COLOR;
   LogOnce(state, std::format("the swapchain's images keep VkFormat {}, {}", uint32_t(game.imageFormat), reason));
   return game.imageFormat;
}

void SetSwapchain(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, VkFormat format)
{
   if (!dispatch.upgrades)
      return;
   dispatch.upgrades->swapchain_format = format != game.imageFormat ? game.imageFormat : VK_FORMAT_UNDEFINED;
   dispatch.upgrades->swapchain_size = game.imageExtent;
}

void AddSwapchainImage(const DeviceDispatch& dispatch, VkImage image, const VkSwapchainCreateInfoKHR& game, VkFormat format, VkImageUsageFlags usage)
{
   if (!dispatch.upgrades)
      return;
   VkImageCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = game.imageFormat,
      .extent = {game.imageExtent.width, game.imageExtent.height, 1},
      .mipLevels = 1,
      .arrayLayers = game.imageArrayLayers,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .usage = usage,
   };
   if (format == game.imageFormat)
      return AddPlain(*dispatch.upgrades, image, info, game.imageUsage, true);
   const TextureInfo described = Describe(info);
   TextureInfo upgraded = described;
   upgraded.format = Utils::Format::Vulkan::ToDXGI(format);
   info.format = format;
   Add(dispatch, image, info, {game.imageFormat, format}, described, upgraded, game.imageUsage);
}

void RemoveImage(DeviceState& state, VkImage image)
{
   state.images.Remove(image);
   state.plain_images.Remove(image);
}

VkFormat GetRealFormat(const DeviceDispatch& dispatch, VkImage image)
{
   DeviceState* state = GetActive(dispatch);
   const std::shared_ptr<const Image> found = state ? state->images.Find(image) : nullptr;
   return found && found->HasOtherFormat() ? found->format.real : VK_FORMAT_UNDEFINED;
}

VkImageViewCreateInfo GetViewInfo(const DeviceDispatch& dispatch, const VkImageViewCreateInfo& game)
{
   VkImageViewCreateInfo info = game;
   DeviceState* state = GetActive(dispatch);
   const std::shared_ptr<const Image> image = state ? state->images.Find(game.image) : nullptr;
   if (!image || !image->HasOtherFormat())
      return info;
   // Only an image that didn't list its views' formats gets here with one of these
   if (IsInteger(game.format) || IsSrgb(game.format) != IsSrgb(image->format.game))
      LogOnce(*state, std::format("a view of VkFormat {} reads an upgraded image of VkFormat {} as the game doesn't expect", uint32_t(game.format), uint32_t(image->format.game)));
   info.format = image->format.real;
   return info;
}

void AddImageView(const DeviceDispatch& dispatch, VkImageView view, const VkImageViewCreateInfo& game)
{
   DeviceState* state = GetTracking(dispatch);
   if (!state)
      return;
   const std::shared_ptr<const Image> image = FindImage(*state, game.image);
   if (!image)
      return;
   VkImageSubresourceRange range = game.subresourceRange;
   if (range.layerCount == VK_REMAINING_ARRAY_LAYERS)
      range.layerCount = image->layers - range.baseArrayLayer;
   const auto added = std::make_shared<ImageView>(image, game.format, range);
   if (!image->upgraded)
   {
      state->plain_views.Add(view, added);
      return;
   }
   // Once for a handle the driver gives out again
   if (image->HasOtherFormat() && !state->views.Find(view))
   {
      std::scoped_lock lock(state->formats_mutex);
      auto& [real, count] = state->view_formats[game.format];
      real = image->format.real;
      count++;
   }
   state->views.Add(view, added);
}

void RemoveImageView(const DeviceDispatch& dispatch, VkImageView view)
{
   DeviceState* state = GetTracking(dispatch);
   if (!state)
      return;
   state->plain_views.Remove(view);
   const std::shared_ptr<const ImageView> removed = state->views.Remove(view);
   if (!removed || !removed->image->HasOtherFormat())
      return;
   std::scoped_lock lock(state->formats_mutex);
   if (const auto it = state->view_formats.find(removed->game_format); it != state->view_formats.end() && --it->second.second == 0)
      state->view_formats.erase(it);
}

DescriptorRequest::DescriptorRequest(const DeviceDispatch& dispatch, std::span<const VkResourceDescriptorInfoEXT> game) : infos(game.data())
{
   if (!GetActive(dispatch))
      return;
   for (size_t i = 0; i < game.size(); i++)
   {
      if (!HasImage(game[i].type) || !game[i].data.pImage || !game[i].data.pImage->pView)
         continue;
      const VkImageViewCreateInfo view = GetViewInfo(dispatch, *game[i].data.pImage->pView);
      if (view.format == game[i].data.pImage->pView->format)
         continue;
      if (copies.empty())
         copies.assign(game.begin(), game.end());
      View& changed = views.emplace_back(view, *game[i].data.pImage);
      changed.image.pView = &changed.view;
      copies[i].data.pImage = &changed.image;
      infos = copies.data();
   }
}

std::vector<uint32_t> PatchShader(DeviceState& state, std::span<const uint32_t> code)
{
   if (state.storage_formats.empty())
      return {};
   const std::vector<uint32_t>& misdeclared = GetRules().misdeclared_storage_shaders;
   const bool keeps_range = misdeclared.empty() || !std::ranges::contains(misdeclared, Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code.data()), code.size_bytes()}));
   std::expected<std::vector<uint32_t>, std::string> patched = Shaders::Spirv::RemoveStorageFormats(code, state.storage_formats, keeps_range);
   if (patched)
   {
      GetCounters().patched_shaders += patched->empty() ? 0 : 1;
      return std::move(*patched);
   }
   LogOnce(state, std::format("a shader's storage images keep their format, writes to upgraded ones may fail: {}", patched.error()));
   return {};
}

bool PatchInlineCode(DeviceState& state, std::span<VkPipelineShaderStageCreateInfo> stages, Utils::Vulkan::Arena& arena)
{
   bool changed = false;
   for (VkPipelineShaderStageCreateInfo& stage : stages)
   {
      const VkShaderModuleCreateInfo* game = Tracking::Vulkan::GetInlineCode(stage);
      const std::vector<uint32_t> code = game ? PatchShader(state, {game->pCode, game->codeSize / sizeof(uint32_t)}) : std::vector<uint32_t>();
      if (code.empty())
         continue;
      // The structures ahead of it would have to be copied, whatever they are
      if (stage.pNext != game)
      {
         LogOnce(state, "a pipeline has its code after another extension of the stage, its writes to upgraded storage images may fail");
         continue;
      }
      VkShaderModuleCreateInfo patched = *game;
      patched.codeSize = code.size() * sizeof(uint32_t);
      patched.pCode = arena.Copy(code.data(), code.size());
      stage.pNext = arena.Copy(&patched, 1);
      changed = true;
   }
   return changed;
}

Recording* FindRecording(DeviceState& state, VkCommandBuffer command_buffer)
{
   struct Cached
   {
      VkCommandBuffer command_buffer = VK_NULL_HANDLE;
      uint64_t generation = 0;
      Recording* recording = nullptr;
   };

   thread_local Cached cached;
   const uint64_t generation = recordings_generation.load(std::memory_order_acquire);
   if (cached.command_buffer == command_buffer && cached.generation == generation)
      return cached.recording;
   std::shared_lock lock(state.recordings_mutex);
   const auto it = state.recordings.find(command_buffer);
   cached = {command_buffer, generation, it != state.recordings.end() ? it->second.get() : nullptr};
   return cached.recording;
}

void AddCommandPool(const DeviceDispatch& dispatch, VkCommandPool pool, const VkCommandPoolCreateInfo& info)
{
   if (!dispatch.upgrades)
      return;
   std::scoped_lock lock(dispatch.upgrades->recordings_mutex);
   dispatch.upgrades->pools[ToId(pool)].queue_family = info.queueFamilyIndex;
}

void AddCommandBuffers(const DeviceDispatch& dispatch, const VkCommandBufferAllocateInfo& info, const VkCommandBuffer* command_buffers)
{
   if (!dispatch.upgrades)
      return;
   std::scoped_lock lock(dispatch.upgrades->recordings_mutex);
   CommandPool& pool = dispatch.upgrades->pools[ToId(info.commandPool)];
   for (const VkCommandBuffer command_buffer : std::span(command_buffers, info.commandBufferCount))
   {
      auto recording = std::make_unique<Recording>();
      recording->queue_family = pool.queue_family;
      recording->live.secondary = info.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
      pool.command_buffers.push_back(command_buffer);
      dispatch.upgrades->recordings.insert_or_assign(command_buffer, std::move(recording));
   }
   recordings_generation++; // The handle may have been looked up in vain before
}

void RemoveCommandBuffers(const DeviceDispatch& dispatch, VkCommandPool pool, std::span<const VkCommandBuffer> command_buffers)
{
   if (!dispatch.upgrades)
      return;
   DeviceState& state = *dispatch.upgrades;
   std::scoped_lock lock(state.recordings_mutex);
   recordings_generation++;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      const auto it = state.recordings.find(command_buffer);
      if (it == state.recordings.end())
         continue;
      ReleaseTemporaries(state, *it->second);
      state.recordings.erase(it);
      if (const auto owner = state.pools.find(ToId(pool)); owner != state.pools.end())
         std::erase(owner->second.command_buffers, command_buffer);
   }
}

void RemoveCommandPool(const DeviceDispatch& dispatch, VkCommandPool pool)
{
   if (!dispatch.upgrades)
      return;
   CommandPool removed;
   {
      std::scoped_lock lock(dispatch.upgrades->recordings_mutex);
      const auto it = dispatch.upgrades->pools.find(ToId(pool));
      if (it == dispatch.upgrades->pools.end())
         return;
      removed = std::move(it->second);
      dispatch.upgrades->pools.erase(it);
   }
   RemoveCommandBuffers(dispatch, pool, removed.command_buffers);
}

const TargetFormats* GetTargetFormats(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   DeviceState* state = GetActive(dispatch);
   const Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   return recording ? recording->formats : nullptr;
}

void OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipeline pipeline, const TargetFormats* formats)
{
   DeviceState* state = GetActive(dispatch);
   if (Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr)
   {
      recording->pipeline = pipeline;
      recording->pipeline_formats = formats;
      OnBindSeed(*state, *recording);
   }
}

VkPipeline GetPipelineToRebind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   DeviceState* state = GetActive(dispatch);
   Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   if (!recording || recording->pipeline == VK_NULL_HANDLE || recording->formats == recording->pipeline_formats)
      return VK_NULL_HANDLE;
   recording->rebinds = true;
   return recording->pipeline;
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
