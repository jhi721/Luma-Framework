#include "Resources/Vulkan/VulkanHeapTail.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <format>
#include <mutex>
#include <optional>
#include <ranges>
#include <string_view>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Resources {
namespace HeapTail {
namespace Vulkan {
namespace {
namespace Vk = Tracking::Vulkan;
using LumaCBuffers::Vulkan::HeapIndices;
using LumaCBuffers::Vulkan::TextureBinding;
using Utils::Vulkan::FindInChain;

constexpr uint32_t SAMPLERS = Bindings::D3D12_STATIC_SAMPLERS;
constexpr uint32_t TEXTURES = Bindings::VULKAN_TEXTURES;
// At both ends: what is flushed of the mapped memory is rounded to its atoms, 256 bytes at most
constexpr VkDeviceSize PADDING = 256;

std::atomic<uint32_t> tail_count = 0;
std::atomic<uint32_t> without_tail = 0;
std::atomic<uint32_t> block_count = 0;
std::atomic<uint32_t> refusals = 0;
std::mutex error_mutex;
std::string last_error;

constexpr VkDeviceSize Align(VkDeviceSize value, VkDeviceSize alignment)
{
   return (value + alignment - 1) / alignment * alignment;
}

const VkPhysicalDeviceDescriptorHeapPropertiesEXT& GetProperties(const DeviceDispatch& dispatch)
{
   return dispatch.creation.descriptors.heap_properties;
}

// The addresses in a buffer
struct Places
{
   VkDeviceAddress game_end = 0;
   VkDeviceAddress samplers = 0;
   VkDeviceAddress samplers_end = 0;
   VkDeviceAddress textures = 0;
   VkDeviceAddress textures_end = 0;

   Places(const Layout& layout, VkDeviceAddress buffer, VkDeviceSize game_size) : game_end(buffer + game_size)
   {
      samplers = Align(game_end + PADDING, layout.sampler_alignment);
      samplers_end = samplers + SAMPLERS * layout.sampler_stride;
      textures = Align(samplers_end, layout.image_alignment);
      textures_end = textures + VkDeviceSize(BLOCKS) * TEXTURES * layout.image_stride;
   }
};
} // namespace

Layout::Layout(const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties)
    : sampler_alignment(std::max<VkDeviceSize>(properties.samplerDescriptorAlignment, 1)), sampler_stride(Align(properties.samplerDescriptorSize, sampler_alignment)),
      image_alignment(std::max<VkDeviceSize>(properties.imageDescriptorAlignment, 1)), image_stride(Align(properties.imageDescriptorSize, image_alignment))
{
}

class Tail : public std::enable_shared_from_this<Tail>
{
public:
   // The descriptors of a set's textures. Never changed: another one is taken for others.
   struct Block
   {
      Block(std::shared_ptr<Tail> tail, uint32_t index) : tail(std::move(tail)), index(index) { block_count++; }

      ~Block()
      {
         block_count--;
         std::scoped_lock lock(tail->mutex);
         tail->held.reset(index);
      }

      Block(const Block&) = delete;
      Block& operator=(const Block&) = delete;

      const std::shared_ptr<Tail> tail;
      const uint32_t index;
   };

   explicit Tail(VkDeviceSize game_size) : game_size(game_size) { tail_count++; }

   ~Tail() { tail_count--; }

   Tail(const Tail&) = delete;
   Tail& operator=(const Tail&) = delete;

   // One with these bytes, written by `write` when there's none in use. Null if it couldn't be, or without a free one (`full`).
   template <typename Write>
   std::shared_ptr<const Block> GetBlock(const std::vector<std::byte>& bytes, bool& full, Write&& write)
   {
      std::scoped_lock lock(write_mutex);
      // Any, not only the last one: a game may switch between shaders with different textures all the time
      for (const Written& other : written)
      {
         std::shared_ptr<const Block> block = other.block.lock();
         if (block && other.bytes == bytes)
            return block;
      }
      uint32_t index = 0;
      {
         std::scoped_lock held_lock(mutex);
         while (index < BLOCKS && held.test((next + index) % BLOCKS))
            index++;
         full = index == BLOCKS;
         if (full)
            return nullptr;
         index = (next + index) % BLOCKS;
         next = index + 1;
         held.set(index);
      }
      const auto made = std::make_shared<const Block>(shared_from_this(), index);
      if (!write(index))
         return nullptr;
      written[index] = {made, bytes};
      return made;
   }

   // Written once
   template <typename Write>
   bool PutSamplers(Write&& write)
   {
      std::scoped_lock lock(write_mutex);
      has_samplers = has_samplers || write();
      return has_samplers;
   }

   const VkDeviceSize game_size;

private:
   struct Written
   {
      std::weak_ptr<const Block> block;
      std::vector<std::byte> bytes;
   };

   std::mutex write_mutex; // Before the other one and the mapped memory's
   std::array<Written, BLOCKS> written;
   bool has_samplers = false;
   std::mutex mutex;
   std::bitset<BLOCKS> held;
   uint32_t next = 0;
};

namespace {
struct Fit
{
   std::shared_ptr<const Vk::Buffer> buffer;
   VkDeviceAddress address = 0; // The buffer's
   Places places;
   VkDeviceAddress end = 0; // Of the heap with what Luma needs
};

// Where the heap's buffer has room for Luma's descriptors, for a heap Extend changed too
std::expected<Fit, std::string> FindFit(const DeviceDispatch& dispatch, Heap heap, const VkBindHeapInfoEXT& bound)
{
   const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties = GetProperties(dispatch);
   const bool samplers = heap == Heap::Samplers;
   const Vk::Descriptor found = dispatch.objects->descriptors.FindBuffer(bound.heapRange.address);
   if (!found.buffer)
      return std::unexpected("Luma doesn't know the buffer it's in");
   if (!found.buffer->heap_tail)
      return std::unexpected("its buffer couldn't be made larger");
   const VkDeviceAddress address = bound.heapRange.address - found.offset;
   const Layout layout(properties);
   const Places places(layout, address, found.buffer->heap_tail->game_size);
   const VkDeviceAddress end = bound.heapRange.address + bound.heapRange.size;
   // Another heap's reserved range may only be in that heap
   const VkDeviceSize smallest = std::min(properties.minSamplerHeapReservedRange, properties.minResourceHeapReservedRange);
   if (end < places.game_end && places.game_end - end >= smallest)
      return std::unexpected("it isn't at the end of its buffer");
   const VkDeviceAddress wanted = samplers ? places.samplers_end : places.textures_end;
   const VkDeviceSize largest = samplers ? properties.maxSamplerHeapSize : properties.maxResourceHeapSize;
   if (wanted - bound.heapRange.address > largest)
      return std::unexpected(std::format("it would be larger than the device's {} bytes with them", largest));
   const VkDeviceSize alignment = samplers ? layout.sampler_alignment : layout.image_alignment;
   if (bound.heapRange.address % alignment != 0)
      return std::unexpected("its start isn't aligned as its descriptors");
   return Fit{found.buffer, address, places, wanted};
}

std::unexpected<std::string> Refuse(Heap heap, std::string_view reason)
{
   return std::unexpected(std::format("Luma's descriptors can't be in the game's {}: {}", heap == Heap::Samplers ? "sampler heap" : "resource heap", reason));
}

// The buffer behind the bound heap, with all that Luma needs of it bound
std::expected<Fit, std::string> FindBound(const DeviceDispatch& dispatch, Heap heap, const std::optional<VkBindHeapInfoEXT>& bound)
{
   if (!bound)
      return Refuse(heap, "none is bound");
   std::expected<Fit, std::string> fit = FindFit(dispatch, heap, *bound);
   if (!fit)
      return Refuse(heap, fit.error());
   if (bound->heapRange.address + bound->heapRange.size < fit->end)
      return Refuse(heap, "a secondary command buffer inherits it next to a structure Luma doesn't know");
   return fit;
}

std::expected<HeapIndices, std::string> FindIndices(const DeviceDispatch& dispatch, Vk::CommandBuffer& command_buffer, std::span<const TextureBinding> textures, bool reads_samplers)
{
   const LumaCBuffers::Vulkan::DeviceSets* luma_sets = Shaders::Variants::Vulkan::GetLumaSets(dispatch);
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   const Layout layout(GetProperties(dispatch));
   Hooks::Scope::Guard scope;
   HeapIndices indices;
   constexpr std::string_view NOT_MAPPED = "the CPU doesn't have its memory mapped";
   if (!textures.empty())
   {
      const std::expected<Fit, std::string> fit = FindBound(dispatch, Heap::Resources, command_buffer.state.resource_heap);
      if (!fit)
         return std::unexpected(fit.error());
      std::vector<std::byte> bytes(size_t(TEXTURES * layout.image_stride));
      for (const TextureBinding& texture : textures)
      {
         const VkImageViewUsageCreateInfo usage = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = texture.usage};
         VkImageViewCreateInfo view = texture.info;
         view.pNext = texture.usage ? &usage : nullptr;
         const VkImageDescriptorInfoEXT image = {.sType = VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT, .pView = &view, .layout = texture.layout};
         const VkResourceDescriptorInfoEXT info = {.sType = VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .data = {.pImage = &image}};
         const VkHostAddressRangeEXT target = {bytes.data() + (texture.binding - Bindings::VULKAN_FIRST_TEXTURE) * layout.image_stride, size_t(GetProperties(dispatch).imageDescriptorSize)};
         if (const VkResult result = functions.WriteResourceDescriptorsEXT(dispatch.device, 1, &info, &target); result != VK_SUCCESS)
            return std::unexpected(std::format("vkWriteResourceDescriptorsEXT failed ({})", int32_t(result)));
      }
      bool full = false;
      const std::shared_ptr<const Tail::Block> block = fit->buffer->heap_tail->GetBlock(bytes, full, [&](uint32_t index) {
         return Vk::WriteMapped(dispatch, *fit->buffer, fit->places.textures + index * bytes.size() - fit->address, bytes);
      });
      if (full)
         return std::unexpected(std::format("Luma's {} blocks of textures in the game's resource heap are all in use", BLOCKS));
      if (!block)
         return Refuse(Heap::Resources, NOT_MAPPED);
      if (!std::ranges::contains(command_buffer.kept, std::shared_ptr<const void>(block)))
         command_buffer.kept.push_back(block);
      indices.textures = uint32_t((fit->places.textures + block->index * bytes.size() - command_buffer.state.resource_heap->heapRange.address) / layout.image_alignment);
   }
   if (reads_samplers)
   {
      const std::expected<Fit, std::string> fit = FindBound(dispatch, Heap::Samplers, command_buffer.state.sampler_heap);
      if (!fit)
         return std::unexpected(fit.error());
      VkResult result = VK_SUCCESS;
      const bool written = fit->buffer->heap_tail->PutSamplers([&] {
         std::vector<std::byte> bytes(size_t(SAMPLERS * layout.sampler_stride));
         std::array<VkHostAddressRangeEXT, SAMPLERS> targets = {};
         for (size_t i = 0; i < targets.size(); i++)
            targets[i] = {bytes.data() + i * layout.sampler_stride, size_t(GetProperties(dispatch).samplerDescriptorSize)};
         result = functions.WriteSamplerDescriptorsEXT(dispatch.device, SAMPLERS, luma_sets->GetSamplerInfos().data(), targets.data());
         return result == VK_SUCCESS && Vk::WriteMapped(dispatch, *fit->buffer, fit->places.samplers - fit->address, bytes);
      });
      if (result != VK_SUCCESS)
         return std::unexpected(std::format("vkWriteSamplerDescriptorsEXT failed ({})", int32_t(result)));
      if (!written)
         return Refuse(Heap::Samplers, NOT_MAPPED);
      indices.samplers = uint32_t((fit->places.samplers - command_buffer.state.sampler_heap->heapRange.address) / layout.sampler_alignment);
   }
   return indices;
}

// For heaps, which shaders of Luma's can read
bool IsWanted(const DeviceDispatch& dispatch, const VkBufferCreateInfo& info)
{
   if (!dispatch.creation.descriptors.heaps || !dispatch.objects)
      return false;
   // The 64 bit usages replace the others
   const auto* const usages = FindInChain<VkBufferUsageFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR);
   if (!((usages ? usages->usage : info.usage) & VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT))
      return false;
   const LumaCBuffers::Vulkan::DeviceSets* luma_sets = Shaders::Variants::Vulkan::GetLumaSets(dispatch);
   return luma_sets && !luma_sets->GetMappings().empty() && luma_sets->HasTextures();
}
} // namespace

VkDeviceSize GetSize(const DeviceDispatch& dispatch, const VkBufferCreateInfo& info)
{
   if (!IsWanted(dispatch, info))
      return 0;
   constexpr VkBufferCreateFlags REFUSED = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT | VK_BUFFER_CREATE_SPARSE_ALIASED_BIT |
      VK_BUFFER_CREATE_PROTECTED_BIT | VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
   const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties = GetProperties(dispatch);
   const Layout layout(properties);
   const VkDeviceSize size = PADDING + layout.sampler_alignment + SAMPLERS * layout.sampler_stride + layout.image_alignment + VkDeviceSize(BLOCKS) * TEXTURES * layout.image_stride + PADDING;
   // One can be larger than any heap: it has several, and no end that is Luma's
   if ((info.flags & REFUSED) || info.size + size > std::max(properties.maxSamplerHeapSize, properties.maxResourceHeapSize) ||
      FindInChain<VkExternalMemoryBufferCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO) ||
      FindInChain<VkBufferOpaqueCaptureAddressCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO))
      return 0;
   return size;
}

std::shared_ptr<Tail> MakeTail(const DeviceDispatch& dispatch, const VkBufferCreateInfo& game, bool larger)
{
   if (!larger)
   {
      without_tail += IsWanted(dispatch, game);
      return nullptr;
   }
   dispatch.objects->has_heap_tails = true;
   return std::make_shared<Tail>(game.size);
}

void OnRefused(VkResult result)
{
   if (static std::atomic<bool> logged = false; !logged.exchange(true))
      Log::Warning("Vulkan: the driver refused a buffer for the game's descriptor heaps with room for Luma's descriptors ({}), it's made without", int32_t(result));
}

bool HasTails(const DeviceDispatch& dispatch)
{
   return dispatch.objects && dispatch.objects->has_heap_tails.load(std::memory_order_relaxed);
}

VkDeviceSize GetSizeToFill(const DeviceDispatch& dispatch, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size)
{
   if (size != VK_WHOLE_SIZE || !HasTails(dispatch))
      return size;
   const std::shared_ptr<const Vk::Buffer> found = dispatch.objects->buffers.Find(buffer);
   // In fours, as the driver rounds it
   return found && found->heap_tail ? (found->heap_tail->game_size - offset) / 4 * 4 : size;
}

VkBindHeapInfoEXT Extend(const DeviceDispatch& dispatch, Heap heap, const VkBindHeapInfoEXT& game)
{
   VkBindHeapInfoEXT extended = game;
   if (!HasTails(dispatch))
      return extended;
   if (const std::expected<Fit, std::string> fit = FindFit(dispatch, heap, game))
      extended.heapRange.size = std::max(extended.heapRange.size, fit->end - game.heapRange.address);
   return extended;
}

BeginRequest::BeginRequest(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& game) : info(game)
{
   constexpr VkStructureType HEAPS = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT;
   const Vk::CommandBuffer* recorded = HasTails(dispatch) ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   // A primary one's pointer may be anything
   if (!recorded || !recorded->secondary || !game.pInheritanceInfo)
      return;
   const auto* heaps = FindInChain<VkCommandBufferInheritanceDescriptorHeapInfoEXT>(game.pInheritanceInfo->pNext, HEAPS);
   if (!heaps)
      return;
   bool changed = false;
   const auto extend = [&](Heap heap, const VkBindHeapInfoEXT* inherited, VkBindHeapInfoEXT& extended) {
      if (!inherited)
         return;
      extended = Extend(dispatch, heap, *inherited);
      changed |= extended.heapRange.size != inherited->heapRange.size;
   };
   extend(Heap::Resources, heaps->pResourceHeapBindInfo, resources);
   extend(Heap::Samplers, heaps->pSamplerHeapBindInfo, samplers);
   if (!changed || !Upgrade::Vulkan::CopyInherited(game.pInheritanceInfo->pNext, chain, HEAPS))
      return;
   VkCommandBufferInheritanceDescriptorHeapInfoEXT& copy = chain.back().heaps;
   copy.pResourceHeapBindInfo = copy.pResourceHeapBindInfo ? &resources : nullptr;
   copy.pSamplerHeapBindInfo = copy.pSamplerHeapBindInfo ? &samplers : nullptr;
   inheritance = *game.pInheritanceInfo;
   inheritance.pNext = &chain.front();
   info.pInheritanceInfo = &inheritance;
}

std::expected<HeapIndices, std::string> Write(const DeviceDispatch& dispatch, Vk::CommandBuffer& command_buffer, std::span<const TextureBinding> textures, bool reads_samplers)
{
   std::expected<HeapIndices, std::string> indices = FindIndices(dispatch, command_buffer, textures, reads_samplers);
   if (!indices)
   {
      refusals++;
      std::scoped_lock lock(error_mutex);
      last_error = indices.error();
   }
   return indices;
}

Stats GetStats()
{
   std::scoped_lock lock(error_mutex);
   return {tail_count, without_tail, block_count, refusals, last_error};
}
} // namespace Vulkan
} // namespace HeapTail
} // namespace Resources
} // namespace Luma
