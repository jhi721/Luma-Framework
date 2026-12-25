#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <optional>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#include "Utils/Vulkan/VulkanMemory.hpp"

// Copies the game makes in its own format to or from an upgraded image. Vulkan copies are of bytes, only a blit converts: one through an image
// of the game's format gives the bytes the game expects. It scales too, from and to an image that isn't in the game's size.
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace {
// Images of the game's formats kept for the next copies
constexpr size_t MAX_FREE_TEMPORARIES = 32;

constexpr std::string_view NO_MEMORY = "there's no memory for the image it goes through";

struct Area
{
   VkOffset3D offset = {};
   VkExtent3D extent = {};

   bool IsAsLargeAs(const Area& other) const { return extent.width == other.extent.width && extent.height == other.extent.height && extent.depth == other.extent.depth; }

   VkOffset3D GetEnd() const { return {offset.x + int32_t(extent.width), offset.y + int32_t(extent.height), offset.z + int32_t(extent.depth)}; }
};

// A part of an image
struct Part
{
   VkImage image = VK_NULL_HANDLE;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
   VkImageSubresourceLayers layers = {};
   Area area = {};
};

// The game's part of a mip where it is in the image, null for one that is as the game made it. At least a texel.
Area GetArea(const Image* image, uint32_t level, VkOffset3D offset, VkExtent3D extent)
{
   if (!image || !image->IsResized())
      return {offset, extent};
   const Scaling::Box box = Scaling::RescaleBox(
      {uint32_t(offset.x), uint32_t(offset.y), 0, uint32_t(offset.x) + extent.width, uint32_t(offset.y) + extent.height, 1}, image->GetScale(level));
   const Math::uint2 size = image->GetSize(level);
   const uint32_t left = std::min(box.left, size.x - 1), top = std::min(box.top, size.y - 1);
   Scaling::CountCopyBoxRescale();
   return {{int32_t(left), int32_t(top), offset.z}, {std::clamp(box.right, left + 1, size.x) - left, std::clamp(box.bottom, top + 1, size.y) - top, extent.depth}};
}

VkImageSubresourceLayers GetLayers(const Temporary& temporary, VkImageAspectFlags aspects)
{
   return {aspects, 0, 0, temporary.layers};
}

struct Copy
{
   DeviceState& state;
   Recording& recording;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   std::string_view name;

   bool Skip(std::string_view reason) const
   {
      GetCounters().unhandled_copies++;
      LogOnce(state, std::format("{} with an upgraded image was skipped, {}", name, reason));
      return true;
   }

   bool Finish() const
   {
      Barrier();
      GetCounters().converted_copies++;
      return true;
   }

   // Why a blit can't convert or scale it, empty when it can
   std::string_view Check(const Image* image) const
   {
      if (recording.queue_family < state.queue_families.size() && !(state.queue_families[recording.queue_family] & VK_QUEUE_GRAPHICS_BIT))
         return "its queue isn't a graphics one, and only those can convert it";
      if (image && image->HasOtherFormat() && Utils::Format::Vulkan::GetAspects(image->format.game) != VK_IMAGE_ASPECT_COLOR_BIT)
         return "depth formats can't be converted";
      if (image && image->samples != VK_SAMPLE_COUNT_1_BIT)
         return "multisampled images can't be converted or scaled";
      return {};
   }

   // The game's barriers may only wait for its own kind of copy, and Luma's are blits too
   void Barrier() const
   {
      const VkMemoryBarrier barrier = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
      state.functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
   }

   void Transition(const Temporary& temporary, bool read) const
   {
      const VkImageMemoryBarrier barrier = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = VkAccessFlags(read ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT),
         .oldLayout = read ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = read ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = temporary.image,
         .subresourceRange = {Utils::Format::Vulkan::GetAspects(temporary.format), 0, 1, 0, VK_REMAINING_ARRAY_LAYERS},
      };
      state.functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   }

   std::optional<Temporary> Create(VkFormat format, VkImageType type, VkExtent3D extent, uint32_t layers) const
   {
      VkImageCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = type,
         .format = format,
         .extent = extent,
         .mipLevels = 1,
         .arrayLayers = layers,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      };
      // The spec doesn't ask for it, but AMD's driver (measured on 32.0.21045) leaves 0 in an image without it when a blit scales depth to it
      if (Utils::Format::Vulkan::GetAspects(format) != VK_IMAGE_ASPECT_COLOR_BIT)
         info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      Temporary created = {.format = format, .type = type, .extent = extent, .layers = layers};
      if (state.functions.CreateImage(state.device, &info, nullptr, &created.image) != VK_SUCCESS)
         return std::nullopt;
      VkMemoryRequirements requirements = {};
      state.functions.GetImageMemoryRequirements(state.device, created.image, &requirements);
      const VkResult allocated = Utils::Vulkan::AllocateMemory(state.memory, requirements.size, requirements.memoryTypeBits, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0}, [&](uint32_t type) {
         const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
         return state.functions.AllocateMemory(state.device, &allocate, nullptr, &created.memory);
      });
      if (allocated == VK_SUCCESS &&
         state.functions.BindImageMemory(state.device, created.image, created.memory, 0) == VK_SUCCESS)
      {
         created.bytes = requirements.size;
         Allocator::Internal::CountTransient(1, created.bytes);
         return created;
      }
      state.functions.DestroyImage(state.device, created.image, nullptr);
      state.functions.FreeMemory(state.device, created.memory, nullptr);
      return std::nullopt;
   }

   // Ready to be written. None when there's no memory for it.
   std::optional<Temporary> GetTemporary(VkFormat format, VkImageType type, VkExtent3D extent, uint32_t layers) const
   {
      const auto matches = [&](const Temporary& temporary) {
         return temporary.format == format && temporary.type == type && temporary.layers == layers && temporary.extent.width == extent.width &&
            temporary.extent.height == extent.height && temporary.extent.depth == extent.depth;
      };
      std::optional<Temporary> found;
      {
         std::scoped_lock lock(state.temporaries_mutex);
         if (const auto it = std::ranges::find_if(state.free_temporaries, matches); it != state.free_temporaries.end())
         {
            found = *it;
            state.free_temporaries.erase(it);
         }
      }
      if (found)
         Allocator::Internal::counters.transient_hits++;
      else if (found = Create(format, type, extent, layers); found)
         Allocator::Internal::counters.transient_misses++;
      else
         return std::nullopt;
      recording.temporaries.push_back(*found);
      Transition(*found, false);
      return found;
   }

   void Transition(const ImageView& view, VkImageLayout from, VkImageLayout to, bool before) const
   {
      const bool is_read = view.image->samples != VK_SAMPLE_COUNT_1_BIT;
      const VkAccessFlags used = is_read ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
      const VkImageMemoryBarrier barrier = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = before ? VkAccessFlags(VK_ACCESS_MEMORY_WRITE_BIT) : used,
         .dstAccessMask = before ? used : VkAccessFlags(VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
         .oldLayout = from,
         .newLayout = to,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = view.image->handle,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, view.range.baseMipLevel, 1, view.range.baseArrayLayer, view.range.layerCount},
      };
      state.functions.CmdPipelineBarrier(command_buffer, before ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, before ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   }

   // `linear`: between two sizes it's filtered
   void Blit(const Part& source, const Part& target, bool linear) const
   {
      const VkImageBlit region = {source.layers, {source.area.offset, source.area.GetEnd()}, target.layers, {target.area.offset, target.area.GetEnd()}};
      const bool scales = !source.area.IsAsLargeAs(target.area);
      state.functions.CmdBlitImage(command_buffer, source.image, source.layout, target.image, target.layout, 1, &region, scales && linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
      if (scales)
         Scaling::CountScaledBlit();
   }

   // Of the whole temporary image, once it was written
   void BlitFrom(const Temporary& temporary, const Part& target, bool linear) const
   {
      Transition(temporary, true);
      Blit({temporary.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, GetLayers(temporary, target.layers.aspectMask), {{}, temporary.extent}}, target, linear);
   }

   // The temporary image can be read after it
   void BlitTo(const Part& source, const Temporary& temporary, bool linear) const
   {
      Blit(source, {temporary.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, GetLayers(temporary, source.layers.aspectMask), {{}, temporary.extent}}, linear);
      Transition(temporary, true);
   }
};

std::optional<Copy> Start(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::string_view name)
{
   DeviceState* state = GetActive(dispatch);
   Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   return recording ? std::optional<Copy>(Copy{*state, *recording, command_buffer, name}) : std::nullopt;
}

VkBufferImageCopy GetRegion(const VkBufferImageCopy2& region)
{
   return {region.bufferOffset, region.bufferRowLength, region.bufferImageHeight, region.imageSubresource, region.imageOffset, region.imageExtent};
}

VkImageCopy GetRegion(const VkImageCopy2& region)
{
   return {region.srcSubresource, region.srcOffset, region.dstSubresource, region.dstOffset, region.extent};
}

VkImageBlit GetRegion(const VkImageBlit2& region)
{
   return {region.srcSubresource, {region.srcOffsets[0], region.srcOffsets[1]}, region.dstSubresource, {region.dstOffsets[0], region.dstOffsets[1]}};
}

VkImageResolve GetRegion(const VkImageResolve2& region)
{
   return {region.srcSubresource, region.srcOffset, region.dstSubresource, region.dstOffset, region.extent};
}

// Of a "2" command, for the first version's. Only made when one of the images is upgraded.
template <typename Info>
auto GetRegions(const Info& info)
{
   std::vector<decltype(GetRegion(*info.pRegions))> regions;
   for (const auto& region : std::span(info.pRegions, info.regionCount))
      regions.push_back(GetRegion(region));
   return regions;
}

// What's said by VK_REMAINING_ARRAY_LAYERS (maintenance5)
VkImageSubresourceLayers GetLayers(const Image& image, VkImageSubresourceLayers layers)
{
   if (layers.layerCount == VK_REMAINING_ARRAY_LAYERS)
      layers.layerCount = image.layers - layers.baseArrayLayer;
   return layers;
}

// Of a copy between two images, which can be said on one side only
void SetLayers(VkImageSubresourceLayers& source, const Image* from, VkImageSubresourceLayers& target, const Image* to)
{
   if (from)
      source = GetLayers(*from, source);
   if (to)
      target = GetLayers(*to, target);
   if (source.layerCount == VK_REMAINING_ARRAY_LAYERS)
      source.layerCount = target.layerCount;
   if (target.layerCount == VK_REMAINING_ARRAY_LAYERS)
      target.layerCount = source.layerCount;
}

// The upgraded ones of the two images of a copy, which the chains learn from
struct Images
{
   std::shared_ptr<const Image> from;
   std::shared_ptr<const Image> to;
};

Images FindImages(const DeviceDispatch& dispatch, const std::optional<Copy>& copy, VkImage source, VkImage target)
{
   if (!copy)
      return {};
   Images found = {copy->state.images.Find(source), copy->state.images.Find(target)};
   // Were the target upgraded too, this one couldn't be converted any more
   if (Chains::GetMode() < Chains::Mode::Direct || !copy->Check(nullptr).empty())
      return found;
   if (found.from && found.from->HasOtherFormat() && (!found.to || !found.to->HasOtherFormat()))
      LearnFromCopy(copy->state, *found.from, target);
   if (copy->state.scales)
      LearnScaleFromCopy(dispatch, copy->state, source, target);
   return found;
}

// The corners of a blit, which can be in any order
void Rescale(const Image& image, uint32_t level, VkOffset3D (&corners)[2])
{
   if (!image.IsResized())
      return;
   const Math::float2 scale = image.GetScale(level);
   const Math::uint2 size = image.GetSize(level);
   const auto rescale = [](int32_t& first, int32_t& second, float axis_scale, uint32_t axis_size) {
      const bool reversed = second < first, empty = first == second;
      first = std::clamp(int32_t(std::lround(double(first) * axis_scale)), 0, int32_t(axis_size));
      second = std::clamp(int32_t(std::lround(double(second) * axis_scale)), 0, int32_t(axis_size));
      if (first != second || empty)
         return;
      // At least a texel
      int32_t& last = reversed ? first : second;
      int32_t& start = reversed ? second : first;
      (last < int32_t(axis_size) ? last++ : start--);
   };
   rescale(corners[0].x, corners[1].x, scale.x, size.x);
   rescale(corners[0].y, corners[1].y, scale.y, size.y);
   Scaling::CountCopyBoxRescale();
}

// Between two of the same formats, one of them at least resized
bool CopyResized(const Copy& copy, const Image& from, VkImageLayout from_layout, const Image& to, VkImageLayout to_layout, std::span<const VkImageCopy> regions)
{
   Hooks::Scope::Guard scope;
   bool blits = false;
   for (VkImageCopy region : regions)
   {
      SetLayers(region.srcSubresource, &from, region.dstSubresource, &to);
      const Area source = GetArea(&from, region.srcSubresource.mipLevel, region.srcOffset, region.extent);
      const Area target = GetArea(&to, region.dstSubresource.mipLevel, region.dstOffset, region.extent);
      if (source.IsAsLargeAs(target))
      {
         const VkImageCopy scaled = {region.srcSubresource, source.offset, region.dstSubresource, target.offset, source.extent};
         copy.state.functions.CmdCopyImage(copy.command_buffer, from.handle, from_layout, to.handle, to_layout, 1, &scaled);
         continue;
      }
      if (const std::string_view reason = copy.Check(nullptr); !reason.empty())
         return copy.Skip(reason);
      if (from.samples != VK_SAMPLE_COUNT_1_BIT)
         return copy.Skip("multisampled images can't be converted or scaled");
      if (region.srcSubresource.layerCount != region.dstSubresource.layerCount)
         return copy.Skip("it's between the layers of one and the slices of the other");
      if (!std::exchange(blits, true))
         copy.Barrier();
      copy.Blit({from.handle, from_layout, region.srcSubresource, source}, {to.handle, to_layout, region.dstSubresource, target}, from.linear || to.linear);
   }
   if (blits)
      copy.Barrier();
   return true;
}

// Neither of them is looked at otherwise. A copy between two of the game's can still tell what to scale.
bool Follows(const DeviceDispatch& dispatch, VkImage source, VkImage target)
{
   const DeviceState* state = GetActive(dispatch);
   return state && (state->scales || state->images.Find(source) || state->images.Find(target));
}
} // namespace

void DestroyTemporary(const DeviceState& state, const Temporary& temporary)
{
   state.functions.DestroyImage(state.device, temporary.image, nullptr);
   state.functions.FreeMemory(state.device, temporary.memory, nullptr);
   Allocator::Internal::CountTransient(-1, temporary.bytes);
}

void ReleaseTemporaries(DeviceState& state, Recording& recording)
{
   if (recording.temporaries.empty())
      return;
   std::vector<Temporary> removed;
   {
      std::scoped_lock lock(state.temporaries_mutex);
      std::vector<Temporary>& free = state.free_temporaries;
      free.insert(free.end(), recording.temporaries.begin(), recording.temporaries.end());
      if (free.size() > MAX_FREE_TEMPORARIES)
      {
         const auto last = free.end() - ptrdiff_t(MAX_FREE_TEMPORARIES);
         removed.assign(free.begin(), last);
         free.erase(free.begin(), last);
      }
   }
   recording.temporaries.clear();
   Hooks::Scope::Guard scope;
   for (const Temporary& temporary : removed)
      DestroyTemporary(state, temporary);
}

bool CopyBufferToImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout,
   std::span<const VkBufferImageCopy> regions)
{
   const std::optional<Copy> copy = Start(dispatch, command_buffer, "a copy from a buffer");
   const std::shared_ptr<const Image> image = copy ? copy->state.images.Find(target) : nullptr;
   if (!image)
      return false;
   if (const std::string_view reason = copy->Check(image.get()); !reason.empty())
      return copy->Skip(reason);
   Hooks::Scope::Guard scope;
   copy->Barrier();
   for (VkBufferImageCopy region : regions)
   {
      region.imageSubresource = GetLayers(*image, region.imageSubresource);
      const std::optional<Temporary> temporary = copy->GetTemporary(image->format.game, image->type, region.imageExtent, region.imageSubresource.layerCount);
      if (!temporary)
         return copy->Skip(NO_MEMORY);
      VkBufferImageCopy whole = region;
      whole.imageSubresource = GetLayers(*temporary, region.imageSubresource.aspectMask);
      whole.imageOffset = {};
      dispatch.functions.CmdCopyBufferToImage(command_buffer, source, temporary->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
      copy->BlitFrom(*temporary, {target, layout, region.imageSubresource, GetArea(image.get(), region.imageSubresource.mipLevel, region.imageOffset, region.imageExtent)}, image->linear);
   }
   return copy->Finish();
}

bool CopyImageToBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target,
   std::span<const VkBufferImageCopy> regions)
{
   const std::optional<Copy> copy = Start(dispatch, command_buffer, "a copy to a buffer");
   const std::shared_ptr<const Image> image = copy ? copy->state.images.Find(source) : nullptr;
   if (!image)
      return false;
   if (const std::string_view reason = copy->Check(image.get()); !reason.empty())
      return copy->Skip(reason);
   Hooks::Scope::Guard scope;
   copy->Barrier();
   for (VkBufferImageCopy region : regions)
   {
      region.imageSubresource = GetLayers(*image, region.imageSubresource);
      const std::optional<Temporary> temporary = copy->GetTemporary(image->format.game, image->type, region.imageExtent, region.imageSubresource.layerCount);
      if (!temporary)
         return copy->Skip(NO_MEMORY);
      copy->BlitTo({source, layout, region.imageSubresource, GetArea(image.get(), region.imageSubresource.mipLevel, region.imageOffset, region.imageExtent)}, *temporary, image->linear);
      VkBufferImageCopy whole = region;
      whole.imageSubresource = GetLayers(*temporary, region.imageSubresource.aspectMask);
      whole.imageOffset = {};
      dispatch.functions.CmdCopyImageToBuffer(command_buffer, temporary->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, 1, &whole);
   }
   return copy->Finish();
}

bool CopyImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target,
   VkImageLayout target_layout, std::span<const VkImageCopy> regions)
{
   const std::optional<Copy> copy = Start(dispatch, command_buffer, "a copy of an image");
   const auto [from, to] = FindImages(dispatch, copy, source, target);
   if (!from && !to)
      return false;
   if (from && to && from->format == to->format)
      return (from->IsResized() || to->IsResized()) && CopyResized(*copy, *from, source_layout, *to, target_layout, regions);
   for (const Image* image : {from.get(), to.get()})
   {
      if (const std::string_view reason = copy->Check(image); !reason.empty())
         return copy->Skip(reason);
   }
   Hooks::Scope::Guard scope;
   copy->Barrier();
   for (VkImageCopy region : regions)
   {
      SetLayers(region.srcSubresource, from.get(), region.dstSubresource, to.get());
      const uint32_t layers = region.srcSubresource.layerCount;
      if (layers != region.dstSubresource.layerCount)
         return copy->Skip("it's between the layers of one and the slices of the other");
      const Area from_area = GetArea(from.get(), region.srcSubresource.mipLevel, region.srcOffset, region.extent);
      const Area to_area = GetArea(to.get(), region.dstSubresource.mipLevel, region.dstOffset, region.extent);
      VkImageCopy raw = region; // Of the game's bytes
      // Scaled once, never down to the game's size and up again
      if (from && to)
         raw.extent = to_area.extent;
      VkImage raw_source = source;
      VkImageLayout raw_source_layout = source_layout;
      if (from)
      {
         const std::optional<Temporary> temporary = copy->GetTemporary(from->format.game, from->type, raw.extent, layers);
         if (!temporary)
            return copy->Skip(NO_MEMORY);
         copy->BlitTo({source, source_layout, region.srcSubresource, from_area}, *temporary, from->linear);
         raw_source = temporary->image;
         raw_source_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
         raw.srcSubresource = GetLayers(*temporary, region.srcSubresource.aspectMask);
         raw.srcOffset = {};
      }
      if (!to)
      {
         dispatch.functions.CmdCopyImage(command_buffer, raw_source, raw_source_layout, target, target_layout, 1, &raw);
         continue;
      }
      const std::optional<Temporary> temporary = copy->GetTemporary(to->format.game, to->type, raw.extent, layers);
      if (!temporary)
         return copy->Skip(NO_MEMORY);
      raw.dstSubresource = GetLayers(*temporary, region.dstSubresource.aspectMask);
      raw.dstOffset = {};
      dispatch.functions.CmdCopyImage(command_buffer, raw_source, raw_source_layout, temporary->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &raw);
      copy->BlitFrom(*temporary, {target, target_layout, region.dstSubresource, to_area}, to->linear);
   }
   return copy->Finish();
}

bool ResolveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target,
   VkImageLayout target_layout, std::span<const VkImageResolve> regions)
{
   const std::optional<Copy> copy = Start(dispatch, command_buffer, "a resolve");
   const auto [from, to] = FindImages(dispatch, copy, source, target);
   const bool resized = (from && from->IsResized()) || (to && to->IsResized());
   if ((!from && !to) || (!resized && from && to && from->format.real == to->format.real))
      return false;
   if (const std::string_view reason = copy->Check(to.get()); !reason.empty())
      return copy->Skip(reason);
   // A resolve is between two images of one format: the source's
   const VkFormat format = from ? from->format.real : to->format.game;
   Hooks::Scope::Guard scope;
   copy->Barrier();
   for (VkImageResolve region : regions)
   {
      SetLayers(region.srcSubresource, from.get(), region.dstSubresource, to.get());
      const Area from_area = GetArea(from.get(), region.srcSubresource.mipLevel, region.srcOffset, region.extent);
      const Area to_area = GetArea(to.get(), region.dstSubresource.mipLevel, region.dstOffset, region.extent);
      if (from && to && from->format.real == to->format.real && from_area.IsAsLargeAs(to_area))
      {
         const VkImageResolve scaled = {region.srcSubresource, from_area.offset, region.dstSubresource, to_area.offset, from_area.extent};
         dispatch.functions.CmdResolveImage(command_buffer, source, source_layout, target, target_layout, 1, &scaled);
         continue;
      }
      const std::optional<Temporary> temporary = copy->GetTemporary(format, VK_IMAGE_TYPE_2D, from_area.extent, region.srcSubresource.layerCount);
      if (!temporary)
         return copy->Skip(NO_MEMORY);
      const VkImageResolve whole = {region.srcSubresource, from_area.offset, GetLayers(*temporary, VK_IMAGE_ASPECT_COLOR_BIT), {}, from_area.extent};
      dispatch.functions.CmdResolveImage(command_buffer, source, source_layout, temporary->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
      copy->BlitFrom(*temporary, {target, target_layout, region.dstSubresource, to_area}, (from && from->linear) || (to && to->linear));
   }
   return copy->Finish();
}

void ResolveAfterPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   const std::optional<Copy> copy = Start(dispatch, command_buffer, "a pass's resolve");
   if (!copy || copy->recording.resolves.empty())
      return;
   Hooks::Scope::Guard scope;
   for (const PendingResolve& resolve : std::exchange(copy->recording.resolves, {}))
   {
      const ImageView& source = *resolve.source;
      const ImageView& target = *resolve.target;
      std::vector<VkImageResolve> regions;
      const auto add = [&](uint32_t layer, uint32_t count) {
         regions.push_back({
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source.range.baseMipLevel, source.range.baseArrayLayer + layer, count},
            .srcOffset = {resolve.area.offset.x, resolve.area.offset.y, 0},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, target.range.baseMipLevel, target.range.baseArrayLayer + layer, count},
            .dstOffset = {resolve.area.offset.x, resolve.area.offset.y, 0},
            .extent = {resolve.area.extent.width, resolve.area.extent.height, 1},
         });
      };
      if (resolve.view_mask == 0)
         add(0, resolve.layers);
      for (uint32_t layer = 0; layer < 32; layer++)
      {
         if (resolve.view_mask & (1u << layer))
            add(layer, 1);
      }
      copy->Transition(source, resolve.source_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true);
      copy->Transition(target, resolve.keeps_target ? resolve.target_layout : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true);
      ResolveImage(dispatch, command_buffer, source.image->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regions);
      copy->Transition(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, resolve.source_layout, false);
      copy->Transition(target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, resolve.target_layout, false);
   }
}

bool BlitImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target,
   VkImageLayout target_layout, std::span<const VkImageBlit> regions, VkFilter filter)
{
   const std::optional<Copy> copy = Start(dispatch, command_buffer, "a blit");
   const auto [from, to] = FindImages(dispatch, copy, source, target);
   if (!from && !to)
      return false;
   // Blits convert colors by themselves
   const bool color = Utils::Format::Vulkan::GetAspects((from ? from : to)->format.game) == VK_IMAGE_ASPECT_COLOR_BIT;
   const bool converts = !from || !to ? (from ? from : to)->HasOtherFormat() : from->format.real != to->format.real;
   if (!color && converts)
      return copy->Skip("depth formats can't be converted");
   if ((!from || !from->IsResized()) && (!to || !to->IsResized()))
      return false;
   std::vector<VkImageBlit> scaled(regions.begin(), regions.end());
   for (VkImageBlit& region : scaled)
   {
      if (from)
         Rescale(*from, region.srcSubresource.mipLevel, region.srcOffsets);
      if (to)
         Rescale(*to, region.dstSubresource.mipLevel, region.dstOffsets);
   }
   Hooks::Scope::Guard scope;
   dispatch.functions.CmdBlitImage(command_buffer, source, source_layout, target, target_layout, uint32_t(scaled.size()), scaled.data(), filter);
   Scaling::CountScaledBlit();
   return true;
}

bool CopyBufferToImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyBufferToImageInfo2& info)
{
   return Follows(dispatch, VK_NULL_HANDLE, info.dstImage) && CopyBufferToImage(dispatch, command_buffer, info.srcBuffer, info.dstImage, info.dstImageLayout, GetRegions(info));
}

bool CopyImageToBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2& info)
{
   return Follows(dispatch, info.srcImage, VK_NULL_HANDLE) && CopyImageToBuffer(dispatch, command_buffer, info.srcImage, info.srcImageLayout, info.dstBuffer, GetRegions(info));
}

bool CopyImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageInfo2& info)
{
   return Follows(dispatch, info.srcImage, info.dstImage) &&
      CopyImage(dispatch, command_buffer, info.srcImage, info.srcImageLayout, info.dstImage, info.dstImageLayout, GetRegions(info));
}

bool BlitImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBlitImageInfo2& info)
{
   return Follows(dispatch, info.srcImage, info.dstImage) &&
      BlitImage(dispatch, command_buffer, info.srcImage, info.srcImageLayout, info.dstImage, info.dstImageLayout, GetRegions(info), info.filter);
}

bool ResolveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkResolveImageInfo2& info)
{
   return Follows(dispatch, info.srcImage, info.dstImage) &&
      ResolveImage(dispatch, command_buffer, info.srcImage, info.srcImageLayout, info.dstImage, info.dstImageLayout, GetRegions(info));
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
