#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <format>
#include <iterator>

#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Utils/Vulkan/VulkanMemory.hpp"

namespace Luma {
namespace Resources {
namespace LumaCBuffers {
namespace Vulkan {
namespace {
// The static samplers' bindings: a replaced shader's, and those of Luma's own programs, whose registers are shifted
constexpr uint32_t FIRST_SAMPLERS[] = {Bindings::VULKAN_FIRST_SAMPLER, Bindings::VULKAN_FIRST_SAMPLER + Shaders::Compiler::OWN_SPIRV_SAMPLER_SHIFT};
constexpr uint32_t CBUFFERS = 2;
constexpr uint32_t PUSHES = CBUFFERS + Bindings::D3D12_STATIC_SAMPLERS + Bindings::VULKAN_TEXTURES; // Of a set with everything
constexpr uint32_t SAMPLER_BINDINGS = uint32_t(std::size(FIRST_SAMPLERS)) * Bindings::D3D12_STATIC_SAMPLERS;
constexpr uint32_t INDICES_OFFSET = CBUFFERS * sizeof(VkDeviceAddress); // Of HeapIndices, in Luma's push data
static_assert(FIRST_SAMPLERS[1] + Bindings::D3D12_STATIC_SAMPLERS <= Bindings::VULKAN_FIRST_TEXTURE);
} // namespace

DeviceSets::Contents::Contents(const Set& cbuffers, VkDescriptorSet target)
{
   const std::array<uint32_t, 2> slots = {GetOptions().settings_slot, GetOptions().data_slot};
   buffers = {{{cbuffers.buffer, cbuffers.settings_offset, SETTINGS_SIZE}, {cbuffers.buffer, cbuffers.data_offset, DATA_SIZE}}};
   for (size_t i = 0; i < writes.size(); i++)
   {
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = target,
         .dstBinding = slots[i],
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .pBufferInfo = &buffers[i]};
   }
}

std::expected<std::unique_ptr<DeviceSets>, std::string> DeviceSets::Create(const DeviceDispatch& dispatch)
{
   std::unique_ptr<DeviceSets> created(new DeviceSets());
   if (const std::expected<void, std::string> initialized = created->Initialize(dispatch); !initialized)
      return std::unexpected(initialized.error());
   return created;
}

std::expected<void, std::string> DeviceSets::CreateSamplers(const DeviceDispatch& dispatch)
{
   using enum Bindings::StaticSampler;
   constexpr float MAX_ANISOTROPY = 16.f; // Every device with the feature has it
   for (const Bindings::StaticSampler sampler : {PointClamp, LinearClamp, LinearWrap, AnisotropicWrap, PointWrap})
   {
      const bool point = sampler == PointClamp || sampler == PointWrap;
      const VkFilter filter = point ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
      const VkSamplerAddressMode mode = sampler == PointClamp || sampler == LinearClamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
      VkSamplerCreateInfo& info = sampler_infos[size_t(sampler)];
      info = {
         .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
         .magFilter = filter,
         .minFilter = filter,
         .mipmapMode = point ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR,
         .addressModeU = mode,
         .addressModeV = mode,
         .addressModeW = mode,
         // Linear without the feature
         .anisotropyEnable = sampler == AnisotropicWrap && dispatch.creation.sampler_anisotropy,
         .maxAnisotropy = MAX_ANISOTROPY,
         .maxLod = VK_LOD_CLAMP_NONE,
      };
      if (const VkResult result = functions.CreateSampler(device, &info, nullptr, &samplers[size_t(sampler)]); result != VK_SUCCESS)
         return std::unexpected(std::format("vkCreateSampler failed ({})", int32_t(result)));
   }
   return {};
}

std::expected<void, std::string> DeviceSets::Initialize(const DeviceDispatch& dispatch)
{
   Hooks::Scope::Guard scope;
   device = dispatch.device;
   functions = dispatch.functions;
   target = {.device = Device(device), .device_data = Devices::Find(device)};
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (!instance || !instance->get_physical_device_properties || !instance->get_physical_device_memory_properties)
      return std::unexpected("its instance is unknown");
   VkPhysicalDeviceProperties properties = {};
   instance->get_physical_device_properties(dispatch.physical_device, &properties);
   if (properties.limits.maxBoundDescriptorSets <= Bindings::VULKAN_SET)
      return std::unexpected(std::format("it binds {} descriptor sets at most", properties.limits.maxBoundDescriptorSets));

   // Room for the game's own next to them
   constexpr uint32_t MIN_SAMPLERS = 64;
   constexpr uint32_t MIN_TEXTURES = 128;
   has_textures = properties.limits.maxPerStageDescriptorSamplers >= MIN_SAMPLERS && properties.limits.maxPerStageDescriptorSampledImages >= MIN_TEXTURES &&
      properties.limits.maxPerStageResources >= MIN_TEXTURES;
   if (has_textures)
   {
      if (const std::expected<void, std::string> created = CreateSamplers(dispatch); !created)
         return created;
   }

   VkResult result = VK_SUCCESS;
   const auto failed = [&](VkResult next) {
      result = next;
      return result != VK_SUCCESS;
   };
   const auto error = [&](const char* function) { return std::unexpected(std::format("{} failed ({})", function, int32_t(result))); };

   const VkDescriptorSetLayoutCreateInfo empty_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
   std::vector<VkDescriptorSetLayoutBinding> bindings = {
      {.binding = GetOptions().settings_slot, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL},
      {.binding = GetOptions().data_slot, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL},
   };
   for (uint32_t i = 0; has_textures && i < Bindings::D3D12_STATIC_SAMPLERS; i++)
   {
      for (const uint32_t first : FIRST_SAMPLERS)
         bindings.push_back({.binding = first + i,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_ALL,
            .pImmutableSamplers = &samplers[i]});
   }
   for (uint32_t i = 0; has_textures && i < Bindings::VULKAN_TEXTURES; i++)
      bindings.push_back(
         {.binding = Bindings::VULKAN_FIRST_TEXTURE + i, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL});
   const VkDescriptorSetLayoutCreateInfo set_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
   if (failed(functions.CreateDescriptorSetLayout(device, &empty_info, nullptr, &empty_layout)) ||
      failed(functions.CreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout)))
      return error("vkCreateDescriptorSetLayout");
   if (dispatch.creation.descriptors.pushes_with_buffers)
   {
      VkDescriptorSetLayoutCreateInfo empty_buffer_info = empty_info;
      empty_buffer_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
      max_pushes = dispatch.creation.descriptors.max_push_descriptors;
      pushes_textures = has_textures && PUSHES <= max_pushes;
      // Without the samplers of Luma's own programs: devices push few descriptors
      const auto is_pushed = [&](const VkDescriptorSetLayoutBinding& binding) {
         return binding.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            (pushes_textures && (binding.binding < FIRST_SAMPLERS[1] || binding.binding >= Bindings::VULKAN_FIRST_TEXTURE));
      };
      std::vector<VkDescriptorSetLayoutBinding> pushed;
      std::ranges::copy_if(bindings, std::back_inserter(pushed), is_pushed);
      VkDescriptorSetLayoutCreateInfo push_info = set_info;
      push_info.bindingCount = uint32_t(pushed.size());
      push_info.pBindings = pushed.data();
      push_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT | VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
      if (failed(functions.CreateDescriptorSetLayout(device, &empty_buffer_info, nullptr, &empty_buffer_layout)) ||
         failed(functions.CreateDescriptorSetLayout(device, &push_info, nullptr, &push_layout)))
         return error("vkCreateDescriptorSetLayout");
   }
   // Heaps come with the buffer device address feature, which their extension needs
   has_heaps = dispatch.creation.descriptors.heaps && dispatch.creation.descriptors.max_push_data >= PUSH_DATA_SIZE;

   instance->get_physical_device_memory_properties(dispatch.physical_device, &memory_properties);
   if (has_heaps)
   {
      // The end of the push data, which a game fills from its start
      push_data_offset = (dispatch.creation.descriptors.max_push_data - PUSH_DATA_SIZE) / 8 * 8;
      for (const VkDescriptorSetLayoutBinding& binding : std::span(bindings).first(CBUFFERS))
      {
         mappings.push_back({.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT,
            .descriptorSet = Bindings::VULKAN_SET,
            .firstBinding = binding.binding,
            .bindingCount = 1,
            .resourceMask = VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT,
            .source = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT,
            .sourceData = {.pushAddressOffset = push_data_offset + uint32_t(mappings.size() * sizeof(VkDeviceAddress))}});
      }
      const auto map = [&](uint32_t first, uint32_t count, VkSpirvResourceTypeFlagsEXT type, size_t index, VkDeviceSize alignment, VkDeviceSize stride) {
         mappings.push_back({.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT,
            .descriptorSet = Bindings::VULKAN_SET,
            .firstBinding = first,
            .bindingCount = count,
            .resourceMask = type,
            .source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT,
            .sourceData = {.pushIndex = {.pushOffset = push_data_offset + INDICES_OFFSET + uint32_t(index), .heapIndexStride = uint32_t(alignment), .heapArrayStride = uint32_t(stride)}}});
      };
      const HeapTail::Vulkan::Layout heaps(dispatch.creation.descriptors.heap_properties);
      if (has_textures)
      {
         map(Bindings::VULKAN_FIRST_TEXTURE, Bindings::VULKAN_TEXTURES, VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT, offsetof(HeapIndices, textures), heaps.image_alignment, heaps.image_stride);
         map(Bindings::VULKAN_FIRST_SAMPLER, Bindings::D3D12_STATIC_SAMPLERS, VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT, offsetof(HeapIndices, samplers), heaps.sampler_alignment, heaps.sampler_stride);
      }
   }

   return AddPage().transform([&](Page* page) { current = page; });
}

std::expected<DeviceSets::Page*, std::string> DeviceSets::AddPage()
{
   Hooks::Scope::Guard scope;
   auto page = std::make_unique<Page>(*this);
   VkResult result = VK_SUCCESS;
   const auto failed = [&](VkResult next) {
      result = next;
      return result != VK_SUCCESS;
   };
   const auto error = [&](const char* function) { return std::unexpected(std::format("{} failed ({})", function, int32_t(result))); };

   const VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = VkDeviceSize(BLOCK_SIZE) * BLOCKS_PER_FRAME,
      .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | (has_heaps ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u)};
   if (failed(functions.CreateBuffer(device, &buffer_info, nullptr, &page->buffer)))
      return error("vkCreateBuffer");
   VkMemoryRequirements requirements = {};
   functions.GetBufferMemoryRequirements(device, page->buffer, &requirements);
   // Written by the CPU without flushes, in video memory if there is such a type
   constexpr VkMemoryPropertyFlags MAPPED = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   const VkMemoryAllocateFlagsInfo memory_flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   const auto allocate = [&](uint32_t type) {
      const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .pNext = has_heaps ? &memory_flags : nullptr,
         .allocationSize = requirements.size,
         .memoryTypeIndex = type};
      return functions.AllocateMemory(device, &info, nullptr, &page->memory);
   };
   if (failed(Utils::Vulkan::AllocateMemory(memory_properties, requirements.size, requirements.memoryTypeBits, {MAPPED | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, MAPPED}, allocate)))
      return error("vkAllocateMemory");
   if (failed(functions.BindBufferMemory(device, page->buffer, page->memory, 0)))
      return error("vkBindBufferMemory");
   void* data = nullptr;
   if (failed(functions.MapMemory(device, page->memory, 0, VK_WHOLE_SIZE, 0, &data)))
      return error("vkMapMemory");
   page->mapped = static_cast<std::byte*>(data);
   if (has_heaps)
   {
      const VkBufferDeviceAddressInfo address_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = page->buffer};
      page->address = functions.GetBufferDeviceAddress(device, &address_info);
   }

   // The textures of a set that has none take their room too
   const VkDescriptorPoolSize pool_sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, BLOCKS_PER_FRAME * CBUFFERS},
      {VK_DESCRIPTOR_TYPE_SAMPLER, BLOCKS_PER_FRAME * SAMPLER_BINDINGS},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, BLOCKS_PER_FRAME * Bindings::VULKAN_TEXTURES}};
   const VkDescriptorPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = BLOCKS_PER_FRAME,
      .poolSizeCount = has_textures ? uint32_t(std::size(pool_sizes)) : 1,
      .pPoolSizes = pool_sizes};
   if (failed(functions.CreateDescriptorPool(device, &pool_info, nullptr, &page->pool)))
      return error("vkCreateDescriptorPool");
   std::array<VkDescriptorSetLayout, BLOCKS_PER_FRAME> layouts;
   layouts.fill(set_layout);
   const VkDescriptorSetAllocateInfo sets_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = page->pool, .descriptorSetCount = BLOCKS_PER_FRAME, .pSetLayouts = layouts.data()};
   if (failed(functions.AllocateDescriptorSets(device, &sets_info, page->sets.data())))
      return error("vkAllocateDescriptorSets");
   for (uint32_t i = 0; i < BLOCKS_PER_FRAME; i++)
   {
      const VkDeviceSize offset = VkDeviceSize(BLOCK_SIZE) * i;
      Write(page->sets[i], {.buffer = page->buffer, .settings_offset = offset, .data_offset = offset + DATA_OFFSET}, {});
   }
   return pages.emplace_back(std::move(page)).get();
}

DeviceSets::Page::~Page()
{
   owner.functions.DestroyDescriptorPool(owner.device, pool, nullptr);
   owner.functions.DestroyBuffer(owner.device, buffer, nullptr);
   owner.functions.FreeMemory(owner.device, memory, nullptr);
}

void DeviceSets::Write(VkDescriptorSet set, const Set& cbuffers, std::span<const TextureBinding> textures) const
{
   const Contents contents(cbuffers, set);
   std::vector<VkWriteDescriptorSet> writes(contents.writes.begin(), contents.writes.end());
   std::vector<VkDescriptorImageInfo> images;
   images.reserve(textures.size());
   for (const TextureBinding& texture : textures)
      writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = set,
         .dstBinding = texture.binding,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .pImageInfo = &images.emplace_back(VkDescriptorImageInfo{.imageView = texture.view, .imageLayout = texture.layout})});
   functions.UpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
}

DeviceSets::~DeviceSets()
{
   Hooks::Scope::Guard scope;
   pages.clear();
   for (const VkDescriptorSetLayout layout : {set_layout, empty_layout, push_layout, empty_buffer_layout})
   {
      if (layout != VK_NULL_HANDLE)
         functions.DestroyDescriptorSetLayout(device, layout, nullptr);
   }
   for (const VkSampler sampler : samplers)
   {
      if (sampler != VK_NULL_HANDLE)
         functions.DestroySampler(device, sampler, nullptr);
   }
}

std::expected<std::vector<VkDescriptorSetLayout>, std::string> DeviceSets::GetSetLayouts(std::span<const VkDescriptorSetLayout> game, Model model) const
{
   if (model == Model::Buffers && push_layout == VK_NULL_HANDLE)
      return std::unexpected("the game uses descriptor buffers, and the device can't push descriptors with them");
   if (game.size() > Bindings::VULKAN_SET)
      return std::unexpected(std::format("the game uses {} descriptor sets, Luma's is number {}", game.size(), Bindings::VULKAN_SET));
   std::vector<VkDescriptorSetLayout> layouts(game.begin(), game.end());
   layouts.resize(Bindings::VULKAN_SET, model == Model::Buffers ? empty_buffer_layout : empty_layout);
   layouts.push_back(model == Model::Buffers ? push_layout : set_layout);
   return layouts;
}

std::expected<VkPipelineLayout, std::string> DeviceSets::CreateLayout(const VkPipelineLayoutCreateInfo& info, Model model) const
{
   const std::expected<std::vector<VkDescriptorSetLayout>, std::string> layouts = GetSetLayouts({info.pSetLayouts, info.setLayoutCount}, model);
   if (!layouts)
      return std::unexpected(layouts.error());
   VkPipelineLayoutCreateInfo extended = info;
   extended.setLayoutCount = uint32_t(layouts->size());
   extended.pSetLayouts = layouts->data();
   VkPipelineLayout layout = VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   if (const VkResult result = functions.CreatePipelineLayout(device, &extended, nullptr, &layout); result != VK_SUCCESS)
      return std::unexpected(std::format("vkCreatePipelineLayout failed ({})", int32_t(result)));
   return layout;
}

Set DeviceSets::Get()
{
   // Before the lock: the game fills its part of LumaData
   std::array<std::byte, BLOCK_SIZE> contents = {};
   WriteSettings(std::span(contents).first(SETTINGS_SIZE), {}, target);
   WriteData(std::span(contents).subspan(DATA_OFFSET, DATA_SIZE), {}, target);
   const uint64_t now = Shaders::GetFrame();
   std::scoped_lock lock(mutex);
   // A thread that read the frame before another one moved on writes in the new one
   if (now > current->frame && used != 0)
   {
      const auto is_free = [&](const std::unique_ptr<Page>& page) { return now - page->frame >= FRAMES && page->in_use.use_count() == 1; };
      const auto free = std::ranges::find_if(pages, is_free);
      // Without memory for another one, the blocks the last one has left
      if (Page* const next = free != pages.end() ? free->get() : AddPage().value_or(nullptr))
      {
         current = next;
         used = 0;
      }
   }
   current->frame = std::max(current->frame, now);
   if (used == 0 || contents != last)
   {
      if (used < BLOCKS_PER_FRAME)
      {
         std::memcpy(current->mapped + size_t(used) * BLOCK_SIZE, contents.data(), contents.size());
         last = contents;
         used++;
      }
      else if (static std::atomic<bool> logged = false; !logged.exchange(true))
         Log::Error("Shaders: Luma's cbuffers changed more than {} times in a frame, the passes after that read older values", BLOCKS_PER_FRAME);
   }
   return ToSet(*current, used - 1);
}

Set DeviceSets::ToSet(const Page& page, uint32_t index)
{
   const VkDeviceSize offset = VkDeviceSize(BLOCK_SIZE) * index;
   const std::byte* const block = page.mapped + offset;
   return {.handle = page.sets[index],
      .settings = {block, SETTINGS_SIZE},
      .data = {block + DATA_OFFSET, DATA_SIZE},
      .buffer = page.buffer,
      .address = page.address,
      .settings_offset = offset,
      .data_offset = offset + DATA_OFFSET,
      .in_use = &page.in_use};
}

std::string DeviceSets::GetTextureError(Model model) const
{
   if (!has_textures)
      return "the device can't bind as many textures as Luma's descriptor set has";
   if (model == Model::Buffers && !pushes_textures)
      return std::format("the game uses descriptor buffers, and the device pushes {} descriptors at most, Luma's are {}", max_pushes, PUSHES);
   return {};
}

void DeviceSets::BindIndices(VkCommandBuffer command_buffer, const HeapIndices& indices) const
{
   const VkPushDataInfoEXT info = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .offset = push_data_offset + INDICES_OFFSET, .data = {&indices, sizeof(indices)}};
   functions.CmdPushDataEXT(command_buffer, &info);
}

void DeviceSets::Bind(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, Model model, const Set& set,
   std::span<const TextureBinding> textures) const
{
   switch (model)
   {
   case Model::Sets: functions.CmdBindDescriptorSets(command_buffer, bind_point, layout, Bindings::VULKAN_SET, 1, &set.handle, 0, nullptr); break;
   case Model::Buffers:
   {
      const Contents contents(set, VK_NULL_HANDLE);
      std::array<VkWriteDescriptorSet, PUSHES> writes = {};
      std::array<VkDescriptorImageInfo, PUSHES> images = {};
      uint32_t count = uint32_t(std::ranges::copy(contents.writes, writes.begin()).out - writes.begin());
      const auto add = [&](uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo& image) {
         images[count] = image;
         writes[count] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &images[count]};
         count++;
      };
      // Immutable, but they are to be pushed too
      for (uint32_t i = 0; pushes_textures && i < samplers.size(); i++)
         add(Bindings::VULKAN_FIRST_SAMPLER + i, VK_DESCRIPTOR_TYPE_SAMPLER, {.sampler = samplers[i]});
      for (const TextureBinding& texture : textures.first(std::min<size_t>(textures.size(), Bindings::VULKAN_TEXTURES)))
         add(texture.binding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, {.imageView = texture.view, .imageLayout = texture.layout});
      functions.CmdPushDescriptorSet(command_buffer, bind_point, layout, Bindings::VULKAN_SET, count, writes.data());
      break;
   }
   case Model::Heaps:
   {
      const std::array<VkDeviceAddress, 2> addresses = {set.address + set.settings_offset, set.address + set.data_offset}; // In `mappings`' order
      static_assert(sizeof(addresses) == INDICES_OFFSET && INDICES_OFFSET + sizeof(HeapIndices) == PUSH_DATA_SIZE);
      const VkPushDataInfoEXT info = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .offset = push_data_offset, .data = {addresses.data(), sizeof(addresses)}};
      functions.CmdPushDataEXT(command_buffer, &info);
      break;
   }
   }
}
} // namespace Vulkan
} // namespace LumaCBuffers
} // namespace Resources
} // namespace Luma
