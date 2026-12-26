#include "Tracking/Vulkan/VulkanDescriptorMemory.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <tuple>

namespace Luma {
namespace Tracking {
namespace Vulkan {
namespace {
using Shaders::Container::BindingType;

constexpr size_t MAX_RECENT_BUFFERS = 1 << 18;
constexpr size_t MIN_PRUNED_VIEWS = 1 << 12;

bool IsBuffer(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}

// The game destroyed what it's of
bool IsGone(const Objects& objects, const Descriptor& descriptor)
{
   // One described in place lives as long as its image
   const auto is_gone = [&](const ImageView& view) {
      return view.handle != VK_NULL_HANDLE ? objects.image_views.Find(view.handle).get() != &view : view.image && objects.images.Find(view.image->handle) != view.image;
   };
   const Sampler* const sampler = descriptor.sampler.get();
   const Buffer* const buffer = descriptor.buffer_view ? descriptor.buffer_view->buffer.get() : nullptr;
   return (descriptor.image && is_gone(*descriptor.image)) || (sampler && sampler->handle != VK_NULL_HANDLE && objects.samplers.Find(sampler->handle).get() != sampler) ||
      (buffer && objects.buffers.Find(buffer->handle).get() != buffer);
}

Descriptor DescribeAddress(const Objects& objects, VkDeviceAddress address, VkDeviceSize range)
{
   Descriptor descriptor = objects.descriptors.FindBuffer(address);
   descriptor.range = std::min(descriptor.range, range); // VK_WHOLE_SIZE is the largest number
   return descriptor;
}

Descriptor DescribeTexels(const Objects& objects, VkDeviceAddress address, VkDeviceSize range, VkFormat format)
{
   const Descriptor buffer = DescribeAddress(objects, address, range);
   return {.buffer_view = std::make_shared<BufferView>(VkBufferView(VK_NULL_HANDLE), buffer.buffer, format, buffer.offset, buffer.range)};
}

// The driver may write less than the game has room for
std::span<const std::byte> GetWritten(const DeviceDispatch& dispatch, VkDescriptorType type, const VkHostAddressRangeEXT& written)
{
   uint32_t size = dispatch.objects->descriptors.GetSize(type);
   if (size == 0 && dispatch.get_instance_proc_addr)
   {
      const auto get_size = reinterpret_cast<PFN_vkGetPhysicalDeviceDescriptorSizeEXT>(dispatch.get_instance_proc_addr(dispatch.instance, "vkGetPhysicalDeviceDescriptorSizeEXT"));
      size = get_size ? uint32_t(get_size(dispatch.physical_device, type)) : 0;
   }
   return {static_cast<const std::byte*>(written.address), size ? std::min<size_t>(written.size, size) : written.size};
}

template <typename Value>
std::optional<Value> Load(std::span<const std::byte> bytes, size_t offset)
{
   Value value = {};
   if (offset + sizeof(value) > bytes.size())
      return std::nullopt;
   std::memcpy(&value, bytes.data() + offset, sizeof(value));
   return value;
}

template <typename Value>
std::optional<Value> Load(const DescriptorMemory& memory, VkDeviceAddress address)
{
   Value value = {};
   return memory.Read(address, std::as_writable_bytes(std::span(&value, 1))) ? std::optional(value) : std::nullopt;
}

VkSpirvResourceTypeFlagsEXT GetResourceTypes(BindingType type)
{
   switch (type)
   {
   case BindingType::ConstantBuffer: return VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT;
   case BindingType::ShaderResource:
      return VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT | VK_SPIRV_RESOURCE_TYPE_READ_ONLY_IMAGE_BIT_EXT | VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT |
         VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT;
   case BindingType::UnorderedAccess: return VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT | VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT;
   case BindingType::Sampler: return VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT | VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT;
   }
   return 0;
}

std::vector<VkDescriptorType> GetDescriptorTypes(BindingType type)
{
   switch (type)
   {
   case BindingType::ConstantBuffer: return {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
   case BindingType::ShaderResource:
      return {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT};
   case BindingType::UnorderedAccess: return {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER};
   case BindingType::Sampler: return {VK_DESCRIPTOR_TYPE_SAMPLER};
   }
   return {};
}

struct Resolved
{
   VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   Descriptor descriptor;
};

// The formulas are the specification's, by the mapping's source. `binding` counts from the mapping's first one.
std::optional<Resolved> Resolve(const Objects& objects, const HeapMapping& mapping, BindingType type, bool combined, uint32_t binding, const BoundHeaps& heaps,
   std::span<const std::byte> push_data)
{
   const DescriptorMemory& memory = objects.descriptors;
   const VkDescriptorType buffer_type = type == BindingType::ConstantBuffer ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
   const auto load_address = [&](const HeapMapping::Part& part) { return Load<VkDeviceAddress>(push_data, part.push_offset).value_or(0); };
   switch (mapping.source)
   {
   case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT:
   {
      const std::span<const std::byte> contents = push_data.subspan(std::min<size_t>(mapping.resource.push_offset, push_data.size()));
      return Resolved{buffer_type, {.range = contents.size(), .contents = {contents.begin(), contents.end()}}};
   }
   case VK_DESCRIPTOR_MAPPING_SOURCE_RESOURCE_HEAP_DATA_EXT:
      return Resolved{buffer_type, memory.FindBuffer(heaps.resources + mapping.resource.heap_offset + Load<uint32_t>(push_data, mapping.resource.push_offset).value_or(0))};
   case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT: return Resolved{buffer_type, memory.FindBuffer(load_address(mapping.resource))};
   case VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT:
      return Resolved{buffer_type, memory.FindBuffer(Load<VkDeviceAddress>(memory, load_address(mapping.resource) + mapping.resource.address_offset).value_or(0))};
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT:
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT:
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT:
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT: break;
   default: return std::nullopt; // Ray tracing's
   }

   const bool sampler = type == BindingType::Sampler;
   if (sampler && mapping.embedded)
      return Resolved{VK_DESCRIPTOR_TYPE_SAMPLER, {.sampler = mapping.embedded}};
   const HeapMapping::Part& part = sampler && combined ? mapping.sampler : mapping.resource;
   const bool index_array = mapping.source == VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT;
   const bool combined_index = combined && mapping.combined_index;
   const HeapMapping::Part& index_part = combined_index ? mapping.resource : part;
   std::optional<uint32_t> index = 0;
   if (mapping.source == VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT)
      index = Load<uint32_t>(push_data, index_part.push_offset);
   else if (mapping.source != VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT)
      index = Load<uint32_t>(memory, load_address(index_part) + index_part.address_offset + (index_array ? binding * sizeof(uint32_t) : 0));
   if (!index)
      return std::nullopt;
   if (combined_index)
      index = sampler ? *index >> 20 : *index & 0xFFFFF;
   const VkDeviceAddress address = (sampler ? heaps.samplers : heaps.resources) + part.heap_offset + VkDeviceSize(*index) * part.index_stride +
      (index_array ? 0 : VkDeviceSize(binding) * part.array_stride);
   for (const VkDescriptorType candidate : GetDescriptorTypes(type))
   {
      if (std::optional<Descriptor> descriptor = memory.ReadDescriptor(candidate, address))
         return Resolved{candidate, std::move(*descriptor)};
   }
   return std::nullopt;
}
} // namespace

void DescriptorMemory::AddBuffer(const std::shared_ptr<Buffer>& buffer, VkDeviceAddress address)
{
   std::unique_lock lock(buffers_mutex);
   buffer->address = address;
   buffers[address] = buffer;
}

void DescriptorMemory::RemoveBuffer(const Buffer& buffer)
{
   std::unique_lock lock(buffers_mutex);
   // Another buffer may be there by now, on the same memory
   if (const auto it = buffers.find(buffer.address); it != buffers.end() && it->second.get() == &buffer)
      buffers.erase(it);
}

Descriptor DescriptorMemory::FindBuffer(VkDeviceAddress address) const
{
   std::shared_lock lock(buffers_mutex);
   // Buffers can overlap: a small one that ends before the address may start after the one that has it
   auto it = buffers.upper_bound(address);
   for (uint32_t tries = 0; it != buffers.begin() && tries < 16; tries++)
   {
      --it;
      if (const VkDeviceSize offset = address - it->first; offset < it->second->size)
         return {.buffer = it->second, .offset = offset, .range = it->second->size - offset};
   }
   return {};
}

bool DescriptorMemory::Read(VkDeviceAddress address, std::span<std::byte> out) const
{
   const Descriptor found = FindBuffer(address);
   return found.buffer && out.size() <= found.range && CopyMapped(*found.buffer, found.offset, out);
}

void DescriptorMemory::AddDescriptor(const Objects& objects, VkDescriptorType type, std::span<const std::byte> bytes, Descriptor descriptor)
{
   if (size_t(type) >= sizes.size() || bytes.empty())
      return;
   sizes[type].store(uint32_t(bytes.size()), std::memory_order_relaxed);
   std::string key(reinterpret_cast<const char*>(bytes.data()), bytes.size());
   key.push_back(char(type));
   std::unique_lock lock(descriptors_mutex);
   // The bytes can have an address in them, and then the objects of a level leave theirs behind
   if (!IsBuffer(type) && views.size() >= std::max(MIN_PRUNED_VIEWS, pruned_size * 2))
   {
      std::erase_if(views, [&](const auto& entry) { return IsGone(objects, entry.second); });
      pruned_size = views.size();
   }
   if (IsBuffer(type) && recent_buffers.size() >= MAX_RECENT_BUFFERS)
      older_buffers = std::exchange(recent_buffers, {});
   (IsBuffer(type) ? recent_buffers : views).insert_or_assign(std::move(key), std::move(descriptor));
}

std::optional<Descriptor> DescriptorMemory::ReadDescriptor(VkDescriptorType type, VkDeviceAddress address) const
{
   const uint32_t size = GetSize(type);
   std::string key(size + 1, char(type)); // As AddDescriptor's: the bytes, then the type
   if (size == 0 || !Read(address, std::as_writable_bytes(std::span(key)).first(size)))
      return std::nullopt;
   std::shared_lock lock(descriptors_mutex);
   for (const Table* table : {&views, &recent_buffers, &older_buffers})
   {
      if (const auto it = table->find(key); it != table->end())
         return it->second;
   }
   return std::nullopt;
}

uint32_t DescriptorMemory::GetSize(VkDescriptorType type) const
{
   return size_t(type) < sizes.size() ? sizes[type].load(std::memory_order_relaxed) : 0;
}

void AddDescriptor(Objects& objects, const VkDescriptorGetInfoEXT& info, std::span<const std::byte> bytes)
{
   Descriptor descriptor;
   const auto set_image = [&](const VkDescriptorImageInfo* image) {
      if (!image)
         return;
      descriptor.image = objects.image_views.Find(image->imageView);
      descriptor.layout = image->imageLayout;
   };
   switch (info.type)
   {
   case VK_DESCRIPTOR_TYPE_SAMPLER: descriptor.sampler = info.data.pSampler ? objects.samplers.Find(*info.data.pSampler) : nullptr; break;
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      set_image(info.data.pCombinedImageSampler);
      descriptor.sampler = info.data.pCombinedImageSampler ? objects.samplers.Find(info.data.pCombinedImageSampler->sampler) : nullptr;
      break;
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: set_image(info.data.pSampledImage); break; // The union's image pointers are alike
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      if (const VkDescriptorAddressInfoEXT* texels = info.data.pUniformTexelBuffer)
         descriptor = DescribeTexels(objects, texels->address, texels->range, texels->format);
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      if (const VkDescriptorAddressInfoEXT* buffer = info.data.pUniformBuffer)
         descriptor = DescribeAddress(objects, buffer->address, buffer->range);
      break;
   default: return;
   }
   objects.descriptors.AddDescriptor(objects, info.type, bytes, std::move(descriptor));
}

void AddDescriptor(const DeviceDispatch& dispatch, const VkResourceDescriptorInfoEXT& info, const VkHostAddressRangeEXT& written)
{
   Objects& objects = *dispatch.objects;
   Descriptor descriptor;
   switch (info.type)
   {
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      if (const VkImageDescriptorInfoEXT* image = info.data.pImage)
      {
         descriptor.image = image->pView ? MakeImageView(objects, *image->pView) : nullptr;
         descriptor.layout = image->layout;
      }
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      if (const VkTexelBufferDescriptorInfoEXT* texels = info.data.pTexelBuffer)
         descriptor = DescribeTexels(objects, texels->addressRange.address, texels->addressRange.size, texels->format);
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      if (const VkDeviceAddressRangeKHR* buffer = info.data.pAddressRange)
         descriptor = DescribeAddress(objects, buffer->address, buffer->size);
      break;
   default: return;
   }
   objects.descriptors.AddDescriptor(objects, info.type, GetWritten(dispatch, info.type, written), std::move(descriptor));
}

void AddDescriptor(const DeviceDispatch& dispatch, const VkSamplerCreateInfo& info, const VkHostAddressRangeEXT& written)
{
   dispatch.objects->descriptors.AddDescriptor(*dispatch.objects, VK_DESCRIPTOR_TYPE_SAMPLER, GetWritten(dispatch, VK_DESCRIPTOR_TYPE_SAMPLER, written), {.sampler = MakeSampler(info)});
}

HeapMapping MakeMapping(const VkDescriptorSetAndBindingMappingEXT& mapping)
{
   HeapMapping made = {.set = mapping.descriptorSet, .first = mapping.firstBinding, .count = mapping.bindingCount, .types = mapping.resourceMask, .source = mapping.source};
   const VkDescriptorMappingSourceDataEXT& data = mapping.sourceData;
   const VkSamplerCreateInfo* embedded = nullptr;
   switch (mapping.source)
   {
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT:
   {
      const VkDescriptorMappingSourceConstantOffsetEXT& source = data.constantOffset;
      made.resource = {.heap_offset = source.heapOffset, .array_stride = source.heapArrayStride};
      made.sampler = {.heap_offset = source.samplerHeapOffset, .array_stride = source.samplerHeapArrayStride};
      embedded = source.pEmbeddedSampler;
      break;
   }
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT:
   {
      const VkDescriptorMappingSourcePushIndexEXT& source = data.pushIndex;
      made.resource = {.heap_offset = source.heapOffset, .push_offset = source.pushOffset, .index_stride = source.heapIndexStride, .array_stride = source.heapArrayStride};
      made.sampler = {.heap_offset = source.samplerHeapOffset, .push_offset = source.samplerPushOffset, .index_stride = source.samplerHeapIndexStride, .array_stride = source.samplerHeapArrayStride};
      made.combined_index = source.useCombinedImageSamplerIndex != VK_FALSE;
      embedded = source.pEmbeddedSampler;
      break;
   }
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT:
   {
      const VkDescriptorMappingSourceIndirectIndexEXT& source = data.indirectIndex;
      made.resource = {source.heapOffset, source.pushOffset, source.addressOffset, source.heapIndexStride, source.heapArrayStride};
      made.sampler = {source.samplerHeapOffset, source.samplerPushOffset, source.samplerAddressOffset, source.samplerHeapIndexStride, source.samplerHeapArrayStride};
      made.combined_index = source.useCombinedImageSamplerIndex != VK_FALSE;
      embedded = source.pEmbeddedSampler;
      break;
   }
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT:
   {
      const VkDescriptorMappingSourceIndirectIndexArrayEXT& source = data.indirectIndexArray;
      made.resource = {source.heapOffset, source.pushOffset, source.addressOffset, source.heapIndexStride};
      made.sampler = {source.samplerHeapOffset, source.samplerPushOffset, source.samplerAddressOffset, source.samplerHeapIndexStride};
      made.combined_index = source.useCombinedImageSamplerIndex != VK_FALSE;
      embedded = source.pEmbeddedSampler;
      break;
   }
   case VK_DESCRIPTOR_MAPPING_SOURCE_RESOURCE_HEAP_DATA_EXT: made.resource = {.heap_offset = data.heapData.heapOffset, .push_offset = data.heapData.pushOffset}; break;
   case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT: made.resource.push_offset = data.pushDataOffset; break;
   case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT: made.resource.push_offset = data.pushAddressOffset; break;
   case VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT:
      made.resource = {.push_offset = data.indirectAddress.pushOffset, .address_offset = data.indirectAddress.addressOffset};
      break;
   default: break;
   }
   if (embedded)
      made.embedded = MakeSampler(*embedded);
   return made;
}

void VisitDescriptorBuffer(const Objects& objects, const SetLayout& layout, VkDeviceAddress address, uint32_t max_elements,
   const std::function<void(uint32_t slot, uint32_t element, VkDescriptorType type, const Descriptor& descriptor)>& visit)
{
   for (const auto& [slot, binding] : layout.bindings)
   {
      const uint32_t size = objects.descriptors.GetSize(binding.type);
      for (uint32_t element = 0; element < std::min(binding.count, max_elements); element++)
      {
         if (const std::optional<Descriptor> descriptor = objects.descriptors.ReadDescriptor(binding.type, address + binding.offset + VkDeviceSize(element) * size))
            visit(slot, element, binding.type, *descriptor);
      }
   }
}

void VisitHeaps(const Objects& objects, const Shaders::Database::Shader& shader, std::span<const HeapMapping> mappings, const BoundHeaps& heaps,
   std::span<const std::byte> push_data, const std::function<void(uint32_t space, uint32_t slot, VkDescriptorType type, const Descriptor& descriptor)>& visit)
{
   // In order as the sets', and once: a shader can declare a binding with several types
   std::vector<Shaders::Container::Binding> bindings = shader.bindings.bindings;
   const auto get_order = [](const Shaders::Container::Binding& binding) { return std::tuple(binding.space, binding.base, binding.type); };
   std::ranges::sort(bindings, {}, get_order);
   const auto repeated = std::ranges::unique(bindings, {}, get_order);
   bindings.erase(repeated.begin(), repeated.end());
   for (const Shaders::Container::Binding& binding : bindings)
   {
      const auto mapping = std::ranges::find_if(mappings, [&](const HeapMapping& mapping) {
         return mapping.set == binding.space && binding.base >= mapping.first && binding.base - mapping.first < mapping.count && (mapping.types & GetResourceTypes(binding.type));
      });
      if (mapping == mappings.end())
         continue;
      // The two of a combined image sampler are declared at one binding
      const bool combined = Shaders::Container::Declares(shader.bindings, BindingType::Sampler, binding.space, binding.base) &&
         Shaders::Container::Declares(shader.bindings, BindingType::ShaderResource, binding.space, binding.base);
      if (const std::optional<Resolved> resolved = Resolve(objects, *mapping, binding.type, combined, binding.base - mapping->first, heaps, push_data))
         visit(binding.space, binding.base, resolved->type, resolved->descriptor);
   }
}
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
