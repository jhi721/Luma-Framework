#include "Tracking/Vulkan/VulkanObjects.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <string_view>

#include <intrin.h>

#include "Game/GameRegistry.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanDescriptorMemory.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
namespace {
using Utils::Vulkan::FindInChain;

class Hasher
{
public:
   template <typename Value>
   void Add(const Value& value)
   {
      hash = (hash ^ uint64_t(value)) * 0x100000001B3ull;
   }

   void Add(std::string_view text) { Add(Utils::Hash::Name(text)); }

   uint64_t Get() const { return hash; }

private:
   uint64_t hash = 0xCBF29CE484222325ull;
};

// Null for code Luma can't read
Shaders::Database::Shader* TrackCode(Shaders::Spirv::Code& code)
{
   const std::optional<Shaders::Spirv::Module>& reflected = code.GetModule();
   return reflected && reflected->stage ? &Shaders::Database::Track(nullptr, *reflected->stage, code) : nullptr;
}

Shaders::Database::Shader* FindIdentified(const Objects& objects, const VkPipelineShaderStageCreateInfo& stage)
{
   const std::string_view identifier = GetIdentifier(stage);
   if (identifier.empty())
      return nullptr;
   std::shared_lock lock(objects.identified_mutex);
   const auto it = objects.identified.find(std::string(identifier));
   return it != objects.identified.end() ? it->second : nullptr;
}

void AddStage(Objects& objects, Pipeline& pipeline, const VkPipelineShaderStageCreateInfo& info, Hasher& hasher)
{
   const std::optional<ShaderStage> stage = GetStage(info.stage);
   if (!stage)
      return;
   pipeline.stages.Set(*stage);
   Shaders::Database::Shader* shader = nullptr;
   if (info.module != VK_NULL_HANDLE)
   {
      if (const std::shared_ptr<Shaders::Database::Shader*> module = objects.modules.Find(info.module))
         shader = *module;
   }
   else if (const VkShaderModuleCreateInfo* inline_code = GetInlineCode(info))
   {
      Shaders::Spirv::Code code = GetCode(*inline_code);
      shader = TrackCode(code);
   }
   else
      shader = FindIdentified(objects, info);
   if (const auto* heap_mappings = FindInChain<VkShaderDescriptorSetAndBindingMappingInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT))
   {
      pipeline.uses_heaps = true;
      for (const VkDescriptorSetAndBindingMappingEXT& mapping : std::span(heap_mappings->pMappings, heap_mappings->mappingCount))
         pipeline.mappings[size_t(*stage)].push_back(MakeMapping(mapping));
   }
   if (!shader)
      return;
   pipeline.shaders[size_t(*stage)] = shader;
   pipeline.has_callback |= Game::Registry::FindVulkanDrawCallback(shader->hash) != nullptr;
   shader->objects++;
   hasher.Add(uint32_t(*stage));
   hasher.Add(shader->hash);
   hasher.Add(std::string_view(info.pName));
}

// A pipeline library has some of the parts, and a pipeline linked from them none of its own: the pointers of the others may be garbage
VkGraphicsPipelineLibraryFlagsEXT GetParts(const VkGraphicsPipelineCreateInfo& info)
{
   if (const auto* library = FindInChain<VkGraphicsPipelineLibraryCreateInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT))
      return library->flags;
   const auto* libraries = FindInChain<VkPipelineLibraryCreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
   return IsLibrary(info) || (libraries && libraries->libraryCount > 0) ? 0 : ~0u;
}

void ReleaseShaders(const Pipeline& pipeline)
{
   for (Shaders::Database::Shader* shader : pipeline.shaders)
   {
      if (shader)
         shader->objects--;
   }
}

uint64_t GetCompatibility(const RenderPass& render_pass, std::span<const VkFormat> game_formats)
{
   Hasher hasher;
   const auto add = [&](const VkAttachmentReference& reference) {
      const bool used = reference.attachment < render_pass.attachments.size();
      hasher.Add(used ? uint32_t(game_formats.empty() ? render_pass.attachments[reference.attachment].format : game_formats[reference.attachment]) : 0u);
      hasher.Add(used ? uint32_t(render_pass.attachments[reference.attachment].samples) : 0u);
   };
   for (const RenderPass::Subpass& subpass : render_pass.subpasses)
   {
      for (const auto* references : {&subpass.colors, &subpass.inputs})
      {
         // Unused ones at the end are the same as none
         size_t count = references->size();
         while (count > 0 && (*references)[count - 1].attachment == VK_ATTACHMENT_UNUSED)
            count--;
         hasher.Add(count);
         std::ranges::for_each(std::span(*references).first(count), add);
      }
      add(subpass.depth.value_or(VkAttachmentReference{VK_ATTACHMENT_UNUSED}));
   }
   return hasher.Get();
}

template <typename Handle>
void Release(const DeviceDispatch& dispatch, void(VKAPI_PTR* destroy)(VkDevice, Handle, const VkAllocationCallbacks*), Handle handle)
{
   if (destroy && handle != VK_NULL_HANDLE)
      destroy(dispatch.device, handle, nullptr);
}
} // namespace

std::optional<ShaderStage> GetStage(VkShaderStageFlagBits stage)
{
   switch (stage)
   {
   case VK_SHADER_STAGE_VERTEX_BIT: return ShaderStage::Vertex;
   case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: return ShaderStage::Hull;
   case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return ShaderStage::Domain;
   case VK_SHADER_STAGE_GEOMETRY_BIT: return ShaderStage::Geometry;
   case VK_SHADER_STAGE_FRAGMENT_BIT: return ShaderStage::Pixel;
   case VK_SHADER_STAGE_COMPUTE_BIT: return ShaderStage::Compute;
   case VK_SHADER_STAGE_TASK_BIT_EXT: return ShaderStage::Amplification;
   case VK_SHADER_STAGE_MESH_BIT_EXT: return ShaderStage::Mesh;
   default: return std::nullopt;
   }
}

std::span<const VkPipelineShaderStageCreateInfo> GetStages(const VkGraphicsPipelineCreateInfo& info)
{
   const bool has_shaders = (GetParts(info) & (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)) != 0;
   return {info.pStages, has_shaders ? info.stageCount : 0};
}

UsedOutputs GetRenderingOutputs(const VkGraphicsPipelineCreateInfo& info)
{
   if (info.renderPass != VK_NULL_HANDLE || !(GetParts(info) & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT))
      return {};
   const auto* formats = FindInChain<VkPipelineRenderingCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
   if (!formats)
      return {.depth_stencil = false, .colors = false};
   const auto is_used = [](VkFormat format) { return format != VK_FORMAT_UNDEFINED; };
   return {
      .depth_stencil = is_used(formats->depthAttachmentFormat) || is_used(formats->stencilAttachmentFormat),
      .colors = std::ranges::any_of(std::span(formats->pColorAttachmentFormats, formats->colorAttachmentCount), is_used),
   };
}

bool IsLibrary(const VkGraphicsPipelineCreateInfo& info)
{
   // Its flags are instead of the others
   if (const auto* flags = FindInChain<VkPipelineCreateFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR))
      return (flags->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) != 0;
   return (info.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0;
}

const VkShaderModuleCreateInfo* GetInlineCode(const VkPipelineShaderStageCreateInfo& stage)
{
   // Vulkan 1.4 takes the code without a module
   return stage.module == VK_NULL_HANDLE ? FindInChain<VkShaderModuleCreateInfo>(stage.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) : nullptr;
}

std::string_view GetIdentifier(const VkPipelineShaderStageCreateInfo& stage)
{
   if (stage.module != VK_NULL_HANDLE || GetInlineCode(stage))
      return {};
   const auto* info = FindInChain<VkPipelineShaderStageModuleIdentifierCreateInfoEXT>(stage.pNext, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT);
   return info ? std::string_view(reinterpret_cast<const char*>(info->pIdentifier), info->identifierSize) : std::string_view();
}

bool IsNeeded()
{
#if DEVELOPMENT
   return true;
#else
   return Game::Registry::GetRequestedVulkanFunctions().any() || Shaders::IsNeeded();
#endif
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = IsNeeded() ? Hooks::Vulkan::FindDevice(device) : nullptr;
   if (!dispatch)
      return;
#if !DEVELOPMENT
   if (Game::Registry::GetRequestedVulkanFunctions().none() && !dispatch->is_amd_driver)
      return;
#endif
   dispatch->objects = std::make_shared<Objects>();
   if (Resources::Bindings::GetOptions().track_uploads)
      dispatch->objects->uploads = std::make_shared<Uploads>(dispatch->objects->mapped);
   dispatch->objects->restores = Game::Registry::HasVulkanDrawCallbacks() || Splits::IsEnabled();
   constexpr std::array UNFOLLOWED = std::to_array<std::string_view>({VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME, VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME,
      VK_EXT_DISCARD_RECTANGLES_EXTENSION_NAME, VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME, "VK_KHR_line_rasterization", VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME,
      VK_EXT_BLEND_OPERATION_ADVANCED_EXTENSION_NAME, "VK_EXT_attachment_feedback_loop_dynamic_state", "VK_EXT_depth_clamp_control", VK_NV_CLIP_SPACE_W_SCALING_EXTENSION_NAME,
      VK_NV_VIEWPORT_SWIZZLE_EXTENSION_NAME, VK_NV_FRAGMENT_COVERAGE_TO_COLOR_EXTENSION_NAME, VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME, VK_NV_SHADING_RATE_IMAGE_EXTENSION_NAME,
      VK_NV_REPRESENTATIVE_FRAGMENT_TEST_EXTENSION_NAME, VK_NV_COVERAGE_REDUCTION_MODE_EXTENSION_NAME, VK_NV_SCISSOR_EXCLUSIVE_EXTENSION_NAME});
   const auto unfollowed = std::ranges::find_first_of(dispatch->creation.extensions, UNFOLLOWED);
   if (unfollowed != dispatch->creation.extensions.end())
      dispatch->objects->unfollowed_extension = *unfollowed;
}

void OnDestroyDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->objects)
      return;
   // The objects Luma's commands used go first: they are destroyed with the device's functions
   RemoveCommandBuffers(*dispatch->objects);
   // The game's leftovers: only its own objects die with the device, not Luma's
   dispatch->objects->render_passes.RemoveIf([&](const RenderPass& render_pass) {
      Release(*dispatch, dispatch->functions.DestroyRenderPass, render_pass.splittable);
      Release(*dispatch, dispatch->functions.DestroyRenderPass, render_pass.resumed);
      return true;
   });
   const auto release = [](const Pipeline& pipeline) {
      ReleaseShaders(pipeline);
      return true;
   };
   dispatch->objects->pipelines.RemoveIf(release);
   dispatch->objects->shader_objects.RemoveIf(release);
   // Views of the trace may keep its buffers
   {
      std::unique_lock lock(dispatch->objects->mapped->mutex);
      dispatch->objects->mapped->mappings.clear();
      dispatch->objects->mapped->changes.fetch_add(1, std::memory_order_release);
   }
   dispatch->objects->modules.RemoveIf([](Shaders::Database::Shader* shader) {
      shader->objects--;
      return true;
   });
}

VkImageCreateInfo GetReadableInfo(const DeviceDispatch& dispatch, const VkImageCreateInfo& info)
{
   VkImageCreateInfo readable = info;
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   // A chain can limit the usages (external memory, a DRM modifier...). A list of the views' formats and a memory of its own (DOOM's render
   // targets) don't.
   bool limited = false;
   for (const auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
      limited |= chain->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO && chain->sType != VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_IMAGE_CREATE_INFO_NV && !Utils::Vulkan::IsSkippedForImages(chain->sType);
   if (limited || (info.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) || !instance || !instance->get_physical_device_image_format_properties)
      return readable;
   const VkImageUsageFlags usage = info.usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   VkImageFormatProperties properties = {};
   if (instance->get_physical_device_image_format_properties(dispatch.physical_device, info.format, info.imageType, info.tiling, usage, info.flags, &properties) ==
         VK_SUCCESS &&
      (properties.sampleCounts & info.samples) && info.mipLevels <= properties.maxMipLevels && info.arrayLayers <= properties.maxArrayLayers &&
      info.extent.width <= properties.maxExtent.width && info.extent.height <= properties.maxExtent.height && info.extent.depth <= properties.maxExtent.depth)
      readable.usage = usage;
   return readable;
}

VkSwapchainCreateInfoKHR GetReadableInfo(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info)
{
   VkSwapchainCreateInfoKHR readable = info;
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   VkSurfaceCapabilitiesKHR capabilities = {};
   if (instance && instance->get_physical_device_surface_capabilities &&
      instance->get_physical_device_surface_capabilities(dispatch.physical_device, info.surface, &capabilities) == VK_SUCCESS)
      readable.imageUsage |= capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   return readable;
}

void AddImage(Objects& objects, VkImage image, const VkImageCreateInfo& info, VkFormat game_format, const Resources::Chains::Origin& origin, VkExtent3D game_extent)
{
   const bool resized = game_extent.width > 0 && (game_extent.width != info.extent.width || game_extent.height != info.extent.height);
   const Image added = {
      .handle = image,
      .type = info.imageType,
      .format = info.format,
      .extent = info.extent,
      .mips = info.mipLevels,
      .layers = info.arrayLayers,
      .samples = info.samples,
      .readable = (info.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0,
      .usage = info.usage,
      .flags = info.flags,
      .game_format = game_format != info.format ? game_format : VK_FORMAT_UNDEFINED,
      .origin = origin,
      .game_extent = resized ? game_extent : VkExtent3D(),
   };
   objects.images.Add(image, std::make_shared<Image>(added));
}

void AddSwapchainImages(Objects& objects, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& info, std::span<const VkImage> images, VkFormat game_format)
{
   for (const VkImage image : images)
   {
      const Image added = {
         .handle = image,
         .format = info.imageFormat,
         .extent = {info.imageExtent.width, info.imageExtent.height, 1},
         .layers = info.imageArrayLayers,
         .readable = (info.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0,
         .swapchain = swapchain,
         .usage = info.imageUsage,
         .game_format = game_format != info.imageFormat ? game_format : VK_FORMAT_UNDEFINED,
      };
      objects.images.Add(image, std::make_shared<Image>(added));
   }
}

void RemoveSwapchainImages(Objects& objects, VkSwapchainKHR swapchain)
{
   objects.images.RemoveIf([&](const Image& image) { return image.swapchain == swapchain; });
}

std::shared_ptr<ImageView> MakeImageView(Objects& objects, const VkImageViewCreateInfo& info)
{
   auto added = std::make_shared<ImageView>(VkImageView(VK_NULL_HANDLE), objects.images.Find(info.image), info.format, info.subresourceRange, info.viewType, info.components);
   if (added->image)
   {
      VkImageSubresourceRange& range = added->range;
      if (range.levelCount == VK_REMAINING_MIP_LEVELS)
         range.levelCount = added->image->mips - range.baseMipLevel;
      if (range.layerCount == VK_REMAINING_ARRAY_LAYERS)
         range.layerCount = added->image->layers - range.baseArrayLayer;
      // A 2D view of a 3D image: its layers are depth slices, which aren't subresources
      if (added->image->type == VK_IMAGE_TYPE_3D)
      {
         range.baseArrayLayer = 0;
         range.layerCount = 1;
      }
   }
   return added;
}

void AddImageView(Objects& objects, VkImageView view, const VkImageViewCreateInfo& info)
{
   std::shared_ptr<ImageView> added = MakeImageView(objects, info);
   added->handle = view;
   objects.image_views.Add(view, std::move(added));
}

void AddBuffer(Objects& objects, VkBuffer buffer, const VkBufferCreateInfo& info, std::shared_ptr<Resources::HeapTail::Vulkan::Tail> heap_tail)
{
   // The 64 bit usages replace the others, with the same first bits
   const auto* const usages = Utils::Vulkan::FindInChain<VkBufferUsageFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR);
   const VkBufferUsageFlags2KHR usage = usages ? usages->usage : info.usage;
   auto added = std::make_shared<Buffer>(buffer, info.size, (usage & VK_BUFFER_USAGE_2_TRANSFER_SRC_BIT_KHR) != 0, objects.mapped);
   added->flags = info.flags;
   added->usage = usage;
   added->heap_tail = std::move(heap_tail);
   if (usage & VK_BUFFER_USAGE_2_VERTEX_BUFFER_BIT_KHR)
      added->writes = std::make_shared<BufferWrites>();
   // Two with one handle can't be told apart: the first one counts as gone, as a read of its freed memory could crash
   if (const std::shared_ptr<Buffer> replaced = objects.buffers.Add(buffer, std::move(added)))
      replaced->is_removed.store(true, std::memory_order_release);
}

void BindBuffer(Objects& objects, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
   if (const std::shared_ptr<Buffer> bound = objects.buffers.Find(buffer))
   {
      bound->memory_offset = offset;
      bound->memory = memory;
   }
}

void RemoveBuffer(Objects& objects, VkBuffer buffer)
{
   if (const std::shared_ptr<Buffer> removed = objects.buffers.Remove(buffer))
   {
      removed->is_removed.store(true, std::memory_order_release);
      objects.descriptors.RemoveBuffer(*removed);
      if (objects.uploads)
         objects.uploads->RemoveBuffer(*removed);
   }
}

void OnWritten(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size)
{
   if (!buffer.writes)
      return;
   const VkDeviceSize end = offset + std::min(size, buffer.size - std::min(offset, buffer.size));
   BufferWrites& writes = *buffer.writes;
   std::scoped_lock lock(writes.mutex);
   const uint64_t frame = Shaders::GetFrame() + 1;
   const bool continues = writes.frame != 0 && frame - writes.frame < BufferWrites::RECENT_FRAMES;
   writes.begin = continues ? std::min(writes.begin, offset) : offset;
   writes.end = continues ? std::max(writes.end, end) : end;
   writes.frame = frame;
}

bool IsWrittenLately(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size)
{
   if (!buffer.writes)
      return false;
   const VkDeviceSize end = offset + std::min(size, buffer.size - std::min(offset, buffer.size));
   BufferWrites& writes = *buffer.writes;
   std::scoped_lock lock(writes.mutex);
   return writes.frame != 0 && Shaders::GetFrame() + 1 - writes.frame < BufferWrites::RECENT_FRAMES && offset < writes.end && writes.begin < end;
}

void AddBufferAddress(Objects& objects, VkBuffer buffer, VkDeviceAddress address)
{
   if (const std::shared_ptr<Buffer> found = address ? objects.buffers.Find(buffer) : nullptr)
      objects.descriptors.AddBuffer(found, address);
}

void AddBufferView(Objects& objects, VkBufferView view, const VkBufferViewCreateInfo& info)
{
   auto added = std::make_shared<BufferView>(view, objects.buffers.Find(info.buffer), info.format, info.offset, info.range);
   if (added->range == VK_WHOLE_SIZE)
      added->range = added->buffer ? added->buffer->size - info.offset : 0;
   objects.buffer_views.Add(view, std::move(added));
}

std::shared_ptr<Sampler> MakeSampler(const VkSamplerCreateInfo& info)
{
   auto sampler = std::make_shared<Sampler>();
   sampler->mag = info.magFilter;
   sampler->min = info.minFilter;
   sampler->mip = info.mipmapMode;
   sampler->address = {info.addressModeU, info.addressModeV, info.addressModeW};
   sampler->anisotropic = info.anisotropyEnable != VK_FALSE;
   sampler->compare = info.compareEnable != VK_FALSE;
   sampler->mip_lod_bias = info.mipLodBias;
   // The default of the one structure games add
   const auto* chain = static_cast<const VkBaseInStructure*>(info.pNext);
   const bool averages = chain && !chain->pNext && chain->sType == VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO &&
      reinterpret_cast<const VkSamplerReductionModeCreateInfo*>(chain)->reductionMode == VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
   if (!chain || averages)
   {
      sampler->info = info;
      sampler->info->pNext = nullptr;
   }
   return sampler;
}

void AddSampler(Objects& objects, VkSampler sampler, const VkSamplerCreateInfo& info)
{
   std::shared_ptr<Sampler> added = MakeSampler(info);
   added->handle = sampler;
   objects.samplers.AddAlike(sampler, std::move(added)); // The one there may have Luma's copies already
}

void MapMemory(Objects& objects, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void* data)
{
   std::unique_lock lock(objects.mapped->mutex);
   objects.mapped->mappings[ToId(memory)] = {offset, size, static_cast<std::byte*>(data), ++objects.mapped->last_id};
   objects.mapped->changes.fetch_add(1, std::memory_order_release);
}

void UnmapMemory(Objects& objects, VkDeviceMemory memory)
{
   std::unique_lock lock(objects.mapped->mutex);
   objects.mapped->mappings.erase(ToId(memory));
   objects.mapped->changes.fetch_add(1, std::memory_order_release);
}

namespace {
// With the mappings' mutex held. Null for bytes the CPU doesn't have mapped, or not by `mapping` (0: by any).
std::byte* FindMapped(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size, uint64_t mapping = 0)
{
   const auto it = buffer.mapped->mappings.find(ToId(buffer.memory));
   const VkDeviceSize start = buffer.memory_offset + offset;
   if (it == buffer.mapped->mappings.end() || (mapping != 0 && it->second.id != mapping) || start < it->second.offset ||
      (it->second.size != VK_WHOLE_SIZE && start + size > it->second.offset + it->second.size))
      return nullptr;
   return it->second.data + (start - it->second.offset);
}

// Mapped memory is mostly write combined, where each plain load is a trip of its own to the memory: these get whole cache lines
void CopyFromMapped(std::span<std::byte> out, const std::byte* source)
{
   constexpr size_t STEP = sizeof(__m128i);
   static const bool has_streams = IsProcessorFeaturePresent(PF_SSE4_1_INSTRUCTIONS_AVAILABLE);
   size_t done = 0;
   if (has_streams && uintptr_t(source) % STEP == 0)
   {
      _mm_mfence(); // A line that an earlier read left in the CPU's buffers may be older than what was written since
      for (; done + STEP <= out.size(); done += STEP)
         _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data() + done), _mm_stream_load_si128(reinterpret_cast<const __m128i*>(source + done)));
   }
   std::memcpy(out.data() + done, source + done, out.size() - done);
}
} // namespace

std::vector<std::byte> ReadMapped(const Buffer& buffer, VkDeviceSize offset, VkDeviceSize size)
{
   if (buffer.memory == VK_NULL_HANDLE || !buffer.mapped)
      return {};
   std::shared_lock lock(buffer.mapped->mutex);
   const std::byte* data = FindMapped(buffer, offset, size);
   return data ? std::vector<std::byte>(data, data + size) : std::vector<std::byte>();
}

bool CopyMapped(const Buffer& buffer, VkDeviceSize offset, std::span<std::byte> out, uint64_t mapping)
{
   if (buffer.memory == VK_NULL_HANDLE || !buffer.mapped)
      return false;
   std::shared_lock lock(buffer.mapped->mutex);
   const std::byte* data = FindMapped(buffer, offset, out.size(), mapping);
   if (!data)
      return false;
   CopyFromMapped(out, data);
   return true;
}

bool IsMapped(const Buffer& buffer)
{
   if (buffer.memory == VK_NULL_HANDLE || !buffer.mapped)
      return false;
   const uint32_t changes = buffer.mapped->changes.load(std::memory_order_acquire) << 1;
   if (const uint32_t known = buffer.known_mapped.load(std::memory_order_relaxed); (known & ~1u) == changes)
      return (known & 1u) != 0;
   std::shared_lock lock(buffer.mapped->mutex);
   const bool is_mapped = buffer.mapped->mappings.contains(ToId(buffer.memory));
   buffer.known_mapped.store(changes | uint32_t(is_mapped), std::memory_order_relaxed);
   return is_mapped;
}

uint64_t GetMappingId(const Buffer& buffer)
{
   if (buffer.memory == VK_NULL_HANDLE || !buffer.mapped)
      return 0;
   std::shared_lock lock(buffer.mapped->mutex);
   const auto it = buffer.mapped->mappings.find(ToId(buffer.memory));
   return it != buffer.mapped->mappings.end() ? it->second.id : 0;
}

bool WriteMapped(const DeviceDispatch& dispatch, const Buffer& buffer, VkDeviceSize offset, std::span<const std::byte> bytes)
{
   constexpr VkDeviceSize ATOM = 256; // No device has larger ones
   if (buffer.memory == VK_NULL_HANDLE || !buffer.mapped)
      return false;
   std::shared_lock lock(buffer.mapped->mutex);
   std::byte* data = FindMapped(buffer, offset, bytes.size());
   if (!data)
      return false;
   std::memcpy(data, bytes.data(), bytes.size());
   const VkDeviceSize start = (buffer.memory_offset + offset) / ATOM * ATOM;
   const VkDeviceSize end = (buffer.memory_offset + offset + bytes.size() + ATOM - 1) / ATOM * ATOM;
   const VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = buffer.memory, .offset = start, .size = end - start};
   return dispatch.functions.FlushMappedMemoryRanges(dispatch.device, 1, &range) == VK_SUCCESS;
}

void AddSetLayout(const DeviceDispatch& dispatch, VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo& info, const VkDescriptorSetLayoutCreateInfo& created)
{
   Objects& objects = *dispatch.objects;
   auto added = std::make_shared<SetLayout>();
   added->flags = info.flags;
   for (uint32_t i = 0; i < info.bindingCount; i++)
   {
      const VkDescriptorSetLayoutBinding& binding = info.pBindings[i];
      SetLayout::Binding& kept = added->bindings[binding.binding];
      kept.type = binding.descriptorType;
      kept.count = binding.descriptorCount;
      added->count += kept.type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? 0 : kept.count;
      kept.stages = binding.stageFlags;
      if ((info.flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT) && dispatch.functions.GetDescriptorSetLayoutBindingOffsetEXT)
         dispatch.functions.GetDescriptorSetLayoutBindingOffsetEXT(dispatch.device, layout, binding.binding, &kept.offset);
      const bool has_samplers = binding.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || binding.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      for (uint32_t j = 0; has_samplers && binding.pImmutableSamplers && j < binding.descriptorCount; j++)
      {
         const std::shared_ptr<const Sampler>& sampler = kept.immutable_samplers.emplace_back(objects.samplers.Find(binding.pImmutableSamplers[j]));
         kept.immutable_mirrors.push_back(sampler ? Resources::Samplers::Vulkan::ChooseImmutable(dispatch, *sampler) : nullptr);
      }
   }
   for (auto& [index, binding] : added->bindings) // In their order, which the game's isn't always
   {
      binding.first_dynamic = added->dynamic_count;
      added->dynamic_count += IsDynamic(binding.type) ? binding.count : 0;
      added->dynamic_storage_count += binding.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ? binding.count : 0;
   }
   Resources::Samplers::Vulkan::AddLayoutCopy(dispatch, *added, created);
   objects.set_layouts.AddAlike(layout, std::move(added));
}

std::shared_ptr<DescriptorSet> MakeSet(std::shared_ptr<const SetLayout> layout)
{
   auto set = std::make_shared<DescriptorSet>();
   set->layout = std::move(layout);
   return set;
}

void AddOwnSet(Objects& objects, VkDescriptorSet handle, std::shared_ptr<DescriptorSet> set)
{
   objects.sets.Replace(handle, std::move(set));
}

namespace {
void ClearSet(DescriptorSet& set)
{
   std::scoped_lock lock(set.mutex); // GetAll's callers may still have it
   set.Clear();
}

// Puts a set in the pool's next place
void AddSet(Objects& objects, DescriptorPool& pool, VkDescriptorSet handle, VkDescriptorSetLayout layout_handle)
{
   if (pool.used == pool.sets.size())
      pool.sets.emplace_back();
   DescriptorPool::Set& place = pool.sets[pool.used++];
   // Drivers give a reset pool's handles again in the same order: the table has it already
   if (place.handle == handle && IsOnlyOf(place.set, 2))
   {
      if (place.set->layout.get() != objects.set_layouts.Get(layout_handle))
      {
         std::shared_ptr<const SetLayout> other = objects.set_layouts.Find(layout_handle);
         std::scoped_lock lock(place.set->mutex); // As in ClearSet
         place.set->SetLayout(std::move(other));
      }
      objects.sets.Remember(handle, place.set.get());
      return;
   }
   if (place.handle != VK_NULL_HANDLE)
      objects.sets.Remove(place.handle, place.set.get());
   std::shared_ptr<const SetLayout> layout = objects.set_layouts.Find(layout_handle);
   if (place.set && IsOnlyOf(place.set, 1))
      place.set->SetLayout(std::move(layout));
   else
      place.set = MakeSet(std::move(layout));
   place.handle = handle;
   place.set->place = pool.used - 1;
   objects.sets.Replace(handle, place.set);
   objects.sets.Remember(handle, place.set.get()); // It's written next
}
} // namespace

void AddSets(Objects& objects, const VkDescriptorSetAllocateInfo& info, const VkDescriptorSet* sets)
{
   DescriptorPool* pool = objects.descriptor_pools.Get(info.descriptorPool);
   if (!pool)
   {
      objects.descriptor_pools.Replace(info.descriptorPool, std::make_shared<DescriptorPool>());
      pool = objects.descriptor_pools.Get(info.descriptorPool);
   }
   for (uint32_t i = 0; i < info.descriptorSetCount; i++)
      AddSet(objects, *pool, sets[i], info.pSetLayouts[i]);
}

void RemoveSets(Objects& objects, VkDescriptorPool pool, std::span<const VkDescriptorSet> sets)
{
   DescriptorPool* const found = objects.descriptor_pools.Get(pool);
   if (!found)
      return;
   for (const VkDescriptorSet set : sets)
   {
      const std::shared_ptr<DescriptorSet> removed = objects.sets.Remove(set);
      if (!removed)
         continue;
      const size_t index = removed->place;
      if (index >= found->used || found->sets[index].set != removed)
         continue;
      DescriptorPool::Set& place = found->sets[index];
      place.handle = VK_NULL_HANDLE;
      if (IsOnlyOf(removed, 2))
         ClearSet(*removed);
      else
         place.set.reset();
      DescriptorPool::Set& last = found->sets[--found->used];
      if (last.set)
         last.set->place = index;
      std::swap(place, last);
   }
}

void ResetDescriptorPool(Objects& objects, VkDescriptorPool pool)
{
   DescriptorPool* const found = objects.descriptor_pools.Get(pool);
   if (!found)
      return;
   for (DescriptorPool::Set& place : std::span(found->sets).first(found->used))
   {
      if (IsOnlyOf(place.set, 2))
      {
         ClearSet(*place.set);
         continue;
      }
      // What was recorded with it may still read it
      objects.sets.Remove(place.handle, place.set.get());
      place = {};
   }
   found->used = 0;
}

void RemoveDescriptorPool(Objects& objects, VkDescriptorPool pool)
{
   const std::shared_ptr<DescriptorPool> found = objects.descriptor_pools.Remove(pool);
   if (!found)
      return;
   for (const DescriptorPool::Set& place : found->sets)
   {
      if (place.handle != VK_NULL_HANDLE)
         objects.sets.Remove(place.handle, place.set.get());
   }
}

namespace {
using RawWrite = DescriptorSet::RawWrite;

// The one `element` places from the start of `binding`: a write past a binding's end goes on in the next one
Descriptor* FindDescriptor(const SetLayout* layout, DescriptorSet::Bindings& bindings, uint32_t binding, uint32_t element)
{
   if (!layout)
      return nullptr;
   for (auto it = layout->bindings.find(binding); it != layout->bindings.end(); ++it)
   {
      if (element < it->second.count)
      {
         std::vector<Descriptor>& descriptors = bindings[it->first];
         if (descriptors.size() <= element)
            descriptors.resize(size_t(element) + 1);
         return &descriptors[element];
      }
      element -= it->second.count;
   }
   return nullptr;
}

RawWrite GetRaw(const Objects& objects, const VkWriteDescriptorSet& write, const VkWriteDescriptorSetAccelerationStructureKHR* structures, uint32_t index)
{
   RawWrite raw = {.binding = write.dstBinding, .element = write.dstArrayElement + index, .type = write.descriptorType};
   if (HasSampler(write.descriptorType))
   {
      raw.sampler = ToId(write.pImageInfo[index].sampler);
      raw.sampler_version = objects.samplers.GetVersion(raw.sampler);
   }
   switch (write.descriptorType)
   {
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      raw.handle = ToId(write.pImageInfo[index].imageView);
      raw.layout = write.pImageInfo[index].imageLayout;
      raw.version = objects.image_views.GetVersion(raw.handle);
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      raw.handle = ToId(write.pBufferInfo[index].buffer);
      raw.offset = write.pBufferInfo[index].offset;
      raw.range = write.pBufferInfo[index].range;
      raw.version = objects.buffers.GetVersion(raw.handle);
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      raw.handle = ToId(write.pTexelBufferView[index]);
      raw.version = objects.buffer_views.GetVersion(raw.handle);
      break;
   case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
      // In the chain, but for the writes of a template
      raw.handle = ToId(structures ? structures->pAccelerationStructures[index] : *reinterpret_cast<const VkAccelerationStructureKHR*>(write.pTexelBufferView));
      break;
   default: break;
   }
   return raw;
}

Descriptor Find(const Objects& objects, const RawWrite& raw)
{
   Descriptor value;
   value.layout = raw.layout;
   value.is_null = raw.handle == 0 && raw.type != VK_DESCRIPTOR_TYPE_SAMPLER;
   if (HasSampler(raw.type))
      value.sampler = objects.samplers.Find(raw.sampler, raw.sampler_version);
   switch (raw.type)
   {
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: value.image = objects.image_views.Find(raw.handle, raw.version); break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      value.buffer = objects.buffers.Find(raw.handle, raw.version);
      value.offset = raw.offset;
      value.range = raw.range;
      if (value.range == VK_WHOLE_SIZE)
         value.range = value.buffer ? value.buffer->size - value.offset : 0;
      break;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: value.buffer_view = objects.buffer_views.Find(raw.handle, raw.version); break;
   case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: value.acceleration_structure = (VkAccelerationStructureKHR)raw.handle; break;
   default: value.is_null = false;
   }
   value.is_gone = raw.handle != 0 && !value.image && !value.buffer && !value.buffer_view && value.acceleration_structure == VK_NULL_HANDLE;
   return value;
}

void Store(const SetLayout* layout, DescriptorSet::Bindings& bindings, const RawWrite& raw, Descriptor value)
{
   Descriptor* const descriptor = FindDescriptor(layout, bindings, raw.binding, raw.element);
   if (!descriptor)
      return;
   if (raw.sampler != 0 && !value.sampler)
   {
      // The game's is ignored, so maybe garbage, in place of an immutable one
      const auto binding = layout->bindings.find(raw.binding);
      value.is_gone |= binding != layout->bindings.end() && binding->second.immutable_samplers.empty();
   }
   // An immutable sampler stays
   if (!value.sampler)
   {
      value.sampler = std::move(descriptor->sampler);
      value.mirror = std::move(descriptor->mirror);
   }
   *descriptor = std::move(value);
}

// Calls `visit` for a template's update as writes to no set
template <typename Visit>
void ForEachWrite(const UpdateTemplate& update_template, const void* data, Visit&& visit)
{
   for (const VkDescriptorUpdateTemplateEntry& entry : update_template.entries)
   {
      // Its count is in bytes
      if (entry.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
         continue;
      for (uint32_t i = 0; i < entry.descriptorCount; i++)
      {
         // The three are told apart by the type
         const std::byte* value = static_cast<const std::byte*>(data) + entry.offset + i * entry.stride;
         visit(VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = entry.dstBinding,
            .dstArrayElement = entry.dstArrayElement + i,
            .descriptorCount = 1,
            .descriptorType = entry.descriptorType,
            .pImageInfo = reinterpret_cast<const VkDescriptorImageInfo*>(value),
            .pBufferInfo = reinterpret_cast<const VkDescriptorBufferInfo*>(value),
            .pTexelBufferView = reinterpret_cast<const VkBufferView*>(value)});
      }
   }
}
} // namespace

const DescriptorSet::Bindings& DescriptorSet::GetBindings(const Objects& objects)
{
   if (!std::exchange(has_immutable, true) && layout)
   {
      for (const auto& [index, binding] : layout->bindings)
      {
         if (binding.immutable_samplers.empty())
            continue;
         std::vector<Descriptor>& descriptors = found[index];
         descriptors.resize(binding.immutable_samplers.size());
         for (size_t i = 0; i < descriptors.size(); i++)
         {
            descriptors[i].sampler = binding.immutable_samplers[i];
            descriptors[i].mirror = binding.immutable_mirrors[i];
         }
      }
   }
   for (const RawWrite& write : raw)
   {
      Descriptor value = Find(objects, write);
      value.mirror = selected.Choose(value.sampler.get());
      Store(layout.get(), found, write, std::move(value));
   }
   raw.clear();
   has_elements = false;
   return found;
}

std::optional<Descriptor> DescriptorSet::Read(const Objects& objects, uint32_t binding, uint32_t element)
{
   // Without elements each one in `raw` is the first of its own binding
   const auto written = has_elements || element > 0 ? raw.end() : std::ranges::find(raw, binding, &RawWrite::binding);
   if (written != raw.end() && !HasSampler(written->type) && layout)
   {
      if (const auto known = layout->bindings.find(binding); known != layout->bindings.end() && known->second.count > 0)
         return Find(objects, *written);
   }
   const Bindings& bindings = GetBindings(objects);
   const auto descriptors = bindings.find(binding);
   return descriptors != bindings.end() && element < descriptors->second.size() ? std::optional(descriptors->second[element]) : std::nullopt;
}

void DescriptorSet::SetBindings(Bindings bindings)
{
   raw.clear();
   has_elements = false;
   samplers = bindings.empty() ? Samplers::None : Samplers::Unknown;
   has_immutable = !bindings.empty();
   found = std::move(bindings);
}

void DescriptorSet::Write(const Objects& objects, const VkWriteDescriptorSet& write, const SamplerSelection& selection)
{
   if (write.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
      return;
   constexpr size_t MAX_RAW = 64; // They are searched one by one
   const auto* structures =
      Utils::Vulkan::FindInChain<VkWriteDescriptorSetAccelerationStructureKHR>(write.pNext, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
   const bool has_samplers = HasSampler(write.descriptorType);
   if (has_samplers && !selected.IsSame(selection))
   {
      GetBindings(objects);
      selected = selection;
      samplers = samplers == Samplers::None ? Samplers::Selected : Samplers::Unknown;
   }
   else if (has_samplers && samplers == Samplers::None)
      samplers = Samplers::Selected;
   for (uint32_t i = 0; i < write.descriptorCount; i++)
   {
      const RawWrite added = GetRaw(objects, write, structures, i);
      const auto last = std::ranges::find_if(raw, [&](const RawWrite& other) { return other.binding == added.binding && other.element == added.element; });
      if (last != raw.end() && !has_elements && added.element == 0)
      {
         *last = added;
         continue;
      }
      // At the end: another one can be of the same descriptor by its place from an earlier binding
      if (last != raw.end())
         raw.erase(last);
      else if (raw.size() == MAX_RAW)
         GetBindings(objects);
      if (raw.capacity() == 0 && layout)
         raw.reserve(std::min<size_t>(layout->count, MAX_RAW));
      raw.push_back(added);
      has_elements |= added.element > 0; // After GetBindings, which resets it
   }
   // Choosing later may give another one
   if (has_samplers && !selection.is_exact)
   {
      GetBindings(objects);
      samplers = Samplers::Unknown;
   }
   ForgetCopies();
}

void DescriptorSet::Write(const Objects& objects, const UpdateTemplate& update_template, const void* data, const SamplerSelection& selection)
{
   ForEachWrite(update_template, data, [&](const VkWriteDescriptorSet& write) { Write(objects, write, selection); });
}

std::optional<Descriptor> DescriptorSet::GetDescriptor(const Objects& objects, uint32_t binding, uint32_t element)
{
   GetBindings(objects);
   const Descriptor* const descriptor = FindDescriptor(layout.get(), found, binding, element);
   return descriptor ? std::optional(*descriptor) : std::nullopt;
}

void DescriptorSet::SetDescriptor(const Objects& objects, uint32_t binding, uint32_t element, Descriptor descriptor)
{
   GetBindings(objects);
   if (Descriptor* const changed = FindDescriptor(layout.get(), found, binding, element))
      *changed = std::move(descriptor);
   samplers = Samplers::Unknown;
   ForgetCopies();
}

void DescriptorSet::CopyFrom(const DescriptorSet& other)
{
   found = other.found;
   raw = other.raw;
   has_elements = other.has_elements;
   has_immutable = other.has_immutable;
   samplers = other.samplers;
   selected = other.selected;
   ForgetCopies();
}

void DescriptorSet::Clear()
{
   for (auto& [slot, descriptors] : found)
      descriptors.clear();
   raw.clear();
   has_elements = false;
   has_immutable = false;
   samplers = Samplers::None;
   ForgetCopies();
}

void DescriptorSet::SetLayout(std::shared_ptr<const Vulkan::SetLayout> other)
{
   if (layout != other)
   {
      Clear(); // GetAll's callers may have read it since the pool's reset
      found.clear();
   }
   layout = std::move(other);
}

bool DescriptorSet::HasSamplersOf(const SamplerSelection& selection) const
{
   return samplers == Samplers::None || (samplers == Samplers::Selected && selected.IsSame(selection));
}

void DescriptorSet::KnowSamplers(const SamplerSelection& selection)
{
   if (!selection.is_exact)
      return;
   samplers = Samplers::Selected;
   selected = selection;
}

void DescriptorSet::ForgetCopies()
{
   checked.reset();
   substitute.reset();
   // At each write, and mostly there is none
   for (Switched& kept : switched)
   {
      if (kept.generation != 0 || kept.copy)
         kept = {};
   }
}

void UpdateSets(Objects& objects, std::span<const VkWriteDescriptorSet> writes, std::span<const VkCopyDescriptorSet> copies, const SamplerSelection& selection)
{
   for (size_t i = 0; i < writes.size();)
   {
      // Mostly all of one
      const VkDescriptorSet handle = writes[i].dstSet;
      DescriptorSet* const set = objects.sets.Get(handle);
      const size_t first = i;
      while (i < writes.size() && writes[i].dstSet == handle)
         i++;
      if (!set)
         continue;
      std::scoped_lock lock(set->mutex);
      for (const VkWriteDescriptorSet& write : writes.subspan(first, i - first))
         set->Write(objects, write, selection);
   }
   for (const VkCopyDescriptorSet& copy : copies)
   {
      const std::shared_ptr<DescriptorSet> source = objects.sets.Find(copy.srcSet);
      const std::shared_ptr<DescriptorSet> destination = objects.sets.Find(copy.dstSet);
      if (!source || !destination)
         continue;
      for (uint32_t i = 0; i < copy.descriptorCount; i++)
      {
         std::optional<Descriptor> value;
         {
            std::scoped_lock lock(source->mutex);
            value = source->GetDescriptor(objects, copy.srcBinding, copy.srcArrayElement + i);
         }
         if (!value)
            continue;
         std::scoped_lock lock(destination->mutex);
         destination->SetDescriptor(objects, copy.dstBinding, copy.dstArrayElement + i, std::move(*value));
      }
   }
}

void UpdateSet(Objects& objects, VkDescriptorSet set, const UpdateTemplate& update_template, const void* data, const SamplerSelection& selection)
{
   if (DescriptorSet* const found = objects.sets.Get(set))
   {
      std::scoped_lock lock(found->mutex);
      found->Write(objects, update_template, data, selection);
   }
}

void AddPipelineLayout(Objects& objects, VkPipelineLayout layout, const VkPipelineLayoutCreateInfo& info)
{
   auto added = std::make_shared<PipelineLayout>();
   for (uint32_t i = 0; i < info.setLayoutCount; i++)
      added->sets.push_back(objects.set_layouts.Find(info.pSetLayouts[i]));
   objects.pipeline_layouts.AddAlike(layout, std::move(added));
}

void AddUpdateTemplate(Objects& objects, VkDescriptorUpdateTemplate update_template, const VkDescriptorUpdateTemplateCreateInfo& info)
{
   auto added = std::make_shared<UpdateTemplate>();
   added->entries.assign(info.pDescriptorUpdateEntries, info.pDescriptorUpdateEntries + info.descriptorUpdateEntryCount);
   for (const VkDescriptorUpdateTemplateEntry& entry : added->entries)
      added->count += entry.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? 0 : entry.descriptorCount; // In bytes
   // Ignored, so maybe garbage, for a template of sets
   if (info.templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR)
      added->bind_point = info.pipelineBindPoint;
   objects.update_templates.AddAlike(update_template, std::move(added));
}

size_t GetTemplateElementSize(VkDescriptorType type)
{
   switch (type)
   {
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: return sizeof(VkBufferView);
   case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: return sizeof(VkAccelerationStructureKHR);
   default: return std::max(sizeof(VkDescriptorImageInfo), sizeof(VkDescriptorBufferInfo));
   }
}

size_t GetTemplateSize(const UpdateTemplate& update_template)
{
   size_t size = 0;
   for (const VkDescriptorUpdateTemplateEntry& entry : update_template.entries)
   {
      if (entry.descriptorCount == 0)
         continue;
      // An inline uniform block's count is in bytes
      const size_t used = entry.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK
         ? entry.descriptorCount
         : (entry.descriptorCount - 1) * entry.stride + GetTemplateElementSize(entry.descriptorType);
      size = std::max(size, entry.offset + used);
   }
   return size;
}

std::vector<VkWriteDescriptorSet> GetWrites(const UpdateTemplate& update_template, const void* data)
{
   std::vector<VkWriteDescriptorSet> writes;
   writes.reserve(update_template.entries.size());
   ForEachWrite(update_template, data, [&](const VkWriteDescriptorSet& write) { writes.push_back(write); });
   return writes;
}

void AddRenderPass(Objects& objects, VkRenderPass render_pass, const VkRenderPassCreateInfo& info, std::span<const VkFormat> game_formats)
{
   // The same handle again: the one there may have Luma's passes already
   if (std::shared_ptr<RenderPass> existing = objects.render_passes.Find(render_pass))
   {
      objects.render_passes.Add(render_pass, std::move(existing));
      return;
   }
   auto added = std::make_shared<RenderPass>();
   const auto* next = static_cast<const VkBaseInStructure*>(info.pNext);
   if (next && next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO)
   {
      const auto& aspects = *reinterpret_cast<const VkRenderPassInputAttachmentAspectCreateInfo*>(next);
      added->input_aspects.assign(aspects.pAspectReferences, aspects.pAspectReferences + aspects.aspectReferenceCount);
      next = next->pNext;
   }
   added->extended = next || info.flags != 0;
   added->attachments.assign(info.pAttachments, info.pAttachments + info.attachmentCount);
   added->dependencies.assign(info.pDependencies, info.pDependencies + info.dependencyCount);
   for (uint32_t i = 0; i < info.subpassCount; i++)
   {
      const VkSubpassDescription& subpass = info.pSubpasses[i];
      RenderPass::Subpass& kept = added->subpasses.emplace_back();
      kept.flags = subpass.flags;
      kept.colors.assign(subpass.pColorAttachments, subpass.pColorAttachments + subpass.colorAttachmentCount);
      kept.inputs.assign(subpass.pInputAttachments, subpass.pInputAttachments + subpass.inputAttachmentCount);
      if (subpass.pResolveAttachments)
         kept.resolves.assign(subpass.pResolveAttachments, subpass.pResolveAttachments + subpass.colorAttachmentCount);
      kept.preserved.assign(subpass.pPreserveAttachments, subpass.pPreserveAttachments + subpass.preserveAttachmentCount);
      if (subpass.pDepthStencilAttachment)
         kept.depth = *subpass.pDepthStencilAttachment;
   }
   added->compatibility = GetCompatibility(*added, game_formats);
   objects.render_passes.Add(render_pass, std::move(added));
}

void AddRenderPass(Objects& objects, VkRenderPass render_pass, const VkRenderPassCreateInfo2& info, std::span<const VkFormat> game_formats)
{
   std::vector<VkAttachmentDescription> attachments;
   std::vector<VkSubpassDependency> dependencies;
   std::vector<VkSubpassDescription> subpasses;
   std::vector<std::vector<VkAttachmentReference>> references; // Moving the inner ones keeps their pointers
   std::vector<VkInputAttachmentAspectReference> input_aspects;
   bool extended = info.pNext != nullptr || info.flags != 0 || info.correlatedViewMaskCount > 0;
   for (const VkAttachmentDescription2& attachment : std::span(info.pAttachments, info.attachmentCount))
   {
      extended |= attachment.pNext != nullptr;
      attachments.push_back({attachment.flags, attachment.format, attachment.samples, attachment.loadOp, attachment.storeOp, attachment.stencilLoadOp,
         attachment.stencilStoreOp, attachment.initialLayout, attachment.finalLayout});
   }
   for (const VkSubpassDependency2& dependency : std::span(info.pDependencies, info.dependencyCount))
   {
      extended |= dependency.pNext != nullptr || dependency.viewOffset != 0;
      dependencies.push_back({dependency.srcSubpass, dependency.dstSubpass, dependency.srcStageMask, dependency.dstStageMask, dependency.srcAccessMask,
         dependency.dstAccessMask, dependency.dependencyFlags});
   }
   const auto convert = [&](const VkAttachmentReference2* from, uint32_t count) -> const VkAttachmentReference* {
      if (!from)
         return nullptr;
      std::vector<VkAttachmentReference>& converted = references.emplace_back();
      for (const VkAttachmentReference2& reference : std::span(from, count))
      {
         extended |= reference.pNext != nullptr;
         converted.push_back({reference.attachment, reference.layout});
      }
      return converted.data();
   };
   for (const VkSubpassDescription2& subpass : std::span(info.pSubpasses, info.subpassCount))
   {
      for (uint32_t i = 0; i < subpass.inputAttachmentCount; i++)
      {
         const VkAttachmentReference2& input = subpass.pInputAttachments[i];
         if (input.attachment < info.attachmentCount && input.aspectMask != 0 && input.aspectMask != Utils::Format::Vulkan::GetAspects(info.pAttachments[input.attachment].format))
            input_aspects.push_back({uint32_t(subpasses.size()), i, input.aspectMask});
      }
      extended |= subpass.pNext != nullptr || subpass.viewMask != 0;
      subpasses.push_back({
         .flags = subpass.flags,
         .pipelineBindPoint = subpass.pipelineBindPoint,
         .inputAttachmentCount = subpass.inputAttachmentCount,
         .pInputAttachments = convert(subpass.pInputAttachments, subpass.inputAttachmentCount),
         .colorAttachmentCount = subpass.colorAttachmentCount,
         .pColorAttachments = convert(subpass.pColorAttachments, subpass.colorAttachmentCount),
         .pResolveAttachments = convert(subpass.pResolveAttachments, subpass.colorAttachmentCount),
         .pDepthStencilAttachment = convert(subpass.pDepthStencilAttachment, 1),
         .preserveAttachmentCount = subpass.preserveAttachmentCount,
         .pPreserveAttachments = subpass.pPreserveAttachments,
      });
   }
   const VkRenderPassInputAttachmentAspectCreateInfo aspects = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO,
      .aspectReferenceCount = uint32_t(input_aspects.size()),
      .pAspectReferences = input_aspects.data()};
   const VkRenderPassCreateInfo converted = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .pNext = extended ? static_cast<const void*>(&info) : input_aspects.empty() ? nullptr
                                                                                  : &aspects, // `info` is only tested
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = uint32_t(subpasses.size()),
      .pSubpasses = subpasses.data(),
      .dependencyCount = uint32_t(dependencies.size()),
      .pDependencies = dependencies.data(),
   };
   AddRenderPass(objects, render_pass, converted, game_formats);
}

void RemoveRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass)
{
   const std::shared_ptr<RenderPass> removed = dispatch.objects->render_passes.Remove(render_pass);
   if (!removed)
      return;
   // The game is done with its pass, so with the ones that stood in for it too
   Release(dispatch, dispatch.functions.DestroyRenderPass, removed->splittable);
   Release(dispatch, dispatch.functions.DestroyRenderPass, removed->resumed);
}

void AddFramebuffer(Objects& objects, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& info)
{
   auto added = std::make_shared<Framebuffer>();
   added->size = {info.width, info.height};
   // An imageless one gets its views when its pass begins
   for (uint32_t i = 0; info.pAttachments && !(info.flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && i < info.attachmentCount; i++)
      added->views.push_back(objects.image_views.Find(info.pAttachments[i]));
   objects.framebuffers.Add(framebuffer, std::move(added));
}

uint32_t GetShaderHash(const Objects& objects, const VkPipelineShaderStageCreateInfo& stage)
{
   if (const VkShaderModuleCreateInfo* code = GetInlineCode(stage))
      return Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code->pCode), code->codeSize});
   if (const Shaders::Database::Shader* shader = FindIdentified(objects, stage))
      return shader->hash;
   const std::shared_ptr<Shaders::Database::Shader*> module = objects.modules.Find(stage.module);
   return module ? (*module)->hash : 0;
}

std::array<uint32_t, Shaders::STAGE_COUNT> GetShaderHashes(const Objects& objects, const VkGraphicsPipelineCreateInfo& info)
{
   std::array<uint32_t, Shaders::STAGE_COUNT> hashes = {};
   const auto* libraries = FindInChain<VkPipelineLibraryCreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
   for (uint32_t i = 0; libraries && i < libraries->libraryCount; i++)
   {
      const std::shared_ptr<const Pipeline> library = objects.pipelines.Find(libraries->pLibraries[i]);
      for (size_t stage = 0; library && stage < hashes.size(); stage++)
      {
         if (library->shaders[stage])
            hashes[stage] = library->shaders[stage]->hash;
      }
   }
   for (const VkPipelineShaderStageCreateInfo& shader : GetStages(info))
   {
      if (const std::optional<ShaderStage> stage = GetStage(shader.stage))
         hashes[size_t(*stage)] = GetShaderHash(objects, shader);
   }
   return hashes;
}

Shaders::Spirv::Code GetCode(const VkShaderModuleCreateInfo& info)
{
   return Shaders::Spirv::Code({reinterpret_cast<const uint8_t*>(info.pCode), info.codeSize});
}

void AddModule(Objects& objects, VkShaderModule module, Shaders::Spirv::Code& code)
{
   Shaders::Database::Shader* shader = TrackCode(code);
   if (!shader)
   {
      objects.ray_modules.Add(module, std::make_shared<uint32_t>(code.GetHash()));
      return;
   }
   shader->objects++;
   objects.modules.Add(module, std::make_shared<Shaders::Database::Shader*>(shader));
}

void RemoveModule(Objects& objects, VkShaderModule module)
{
   if (const std::shared_ptr<Shaders::Database::Shader*> shader = objects.modules.Find(module))
      (*shader)->objects--;
   objects.modules.Remove(module);
   objects.ray_modules.Remove(module);
}

void AddIdentifier(Objects& objects, std::string_view identifier, Shaders::Spirv::Code& code)
{
   Shaders::Database::Shader* shader = TrackCode(code);
   if (!shader)
      return;
   std::unique_lock lock(objects.identified_mutex);
   objects.identified.insert_or_assign(std::string(identifier), shader);
}

void AddPipeline(Objects& objects, VkPipeline pipeline, const VkGraphicsPipelineCreateInfo& info, bool has_dynamic_rects)
{
   auto added = std::make_shared<Pipeline>();
   added->handle = pipeline;
   added->has_dynamic_rects = has_dynamic_rects;
   Hasher hasher;
   const VkGraphicsPipelineLibraryFlagsEXT parts = GetParts(info);
   const auto* libraries = FindInChain<VkPipelineLibraryCreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
   added->is_linked = libraries && libraries->libraryCount > 0;
   const auto has = [&](VkGraphicsPipelineLibraryFlagBitsEXT part) { return (parts & part) != 0; };
   for (uint32_t i = 0; libraries && i < libraries->libraryCount; i++)
   {
      const std::shared_ptr<const Pipeline> library = objects.pipelines.Find(libraries->pLibraries[i]);
      if (!library)
         continue;
      hasher.Add(library->hash);
      added->stages |= library->stages;
      added->uses_heaps |= library->uses_heaps;
      added->has_callback |= library->has_callback;
      for (size_t stage = 0; stage < library->mappings.size(); stage++)
      {
         if (!library->mappings[stage].empty())
            added->mappings[stage] = library->mappings[stage];
         if (library->shaders[stage])
         {
            added->shaders[stage] = library->shaders[stage];
            library->shaders[stage]->objects++;
         }
      }
      added->dynamic.Add(library->dynamic);
      if (library->stages.Has(ShaderStage::Vertex) || library->stages.Has(ShaderStage::Mesh))
      {
         added->state.rasterization = library->state.rasterization;
         added->viewports = library->viewports;
         added->scissors = library->scissors;
         added->has_dynamic_rects = library->has_dynamic_rects;
      }
      if (library->has_vertex_input)
      {
         added->has_vertex_input = true;
         added->state.topology = library->state.topology;
      }
      if (library->state.control_points)
         added->state.control_points = library->state.control_points;
      if (library->state.depth_stencil.sType)
         added->state.depth_stencil = library->state.depth_stencil;
      if (!library->blend.targets.empty())
      {
         added->blend = library->blend;
         added->blend_factor = library->blend_factor;
      }
      added->alpha_to_coverage |= library->alpha_to_coverage;
      added->multisample |= library->multisample;
   }
   const bool pre_rasterization = has(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
   const bool fragment = has(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
   const bool output = has(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);
   for (const VkPipelineShaderStageCreateInfo& stage : GetStages(info))
      AddStage(objects, *added, stage, hasher);
   if (const VkPipelineDynamicStateCreateInfo* dynamic = parts ? info.pDynamicState : nullptr)
      added->dynamic.Add({dynamic->pDynamicStates, dynamic->dynamicStateCount});
   const auto is_dynamic = [&](VkDynamicState state) { return added->dynamic.Has(state); };
   if (has(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) && info.pInputAssemblyState && !added->stages.Has(ShaderStage::Mesh))
   {
      added->has_vertex_input = true;
      added->state.topology = info.pInputAssemblyState->topology;
   }
   bool rasterizes = true;
   if (pre_rasterization)
   {
      if (info.pTessellationState && added->stages.Has(ShaderStage::Hull))
         added->state.control_points = info.pTessellationState->patchControlPoints;
      if (info.pRasterizationState)
      {
         rasterizes = !info.pRasterizationState->rasterizerDiscardEnable || is_dynamic(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE);
         added->state.rasterization = *info.pRasterizationState;
         added->state.rasterization.pNext = nullptr;
      }
      // Without rasterization the other states are ignored
      if (const VkPipelineViewportStateCreateInfo* state = rasterizes ? info.pViewportState : nullptr)
      {
         if (state->pViewports && !is_dynamic(VK_DYNAMIC_STATE_VIEWPORT) && !is_dynamic(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT))
            added->viewports.assign(state->pViewports, state->pViewports + state->viewportCount);
         if (state->pScissors && !is_dynamic(VK_DYNAMIC_STATE_SCISSOR) && !is_dynamic(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT))
            added->scissors.assign(state->pScissors, state->pScissors + state->scissorCount);
      }
   }
   const std::shared_ptr<const RenderPass> render_pass = objects.render_passes.Find(info.renderPass);
   UsedOutputs used = GetRenderingOutputs(info);
   if (render_pass && info.subpass < render_pass->subpasses.size())
   {
      const RenderPass::Subpass& subpass = render_pass->subpasses[info.subpass];
      used.depth_stencil = subpass.depth && subpass.depth->attachment != VK_ATTACHMENT_UNUSED;
      used.colors = std::ranges::any_of(subpass.colors, [](const VkAttachmentReference& color) { return color.attachment != VK_ATTACHMENT_UNUSED; });
   }
   if (rasterizes && fragment && used.depth_stencil && info.pDepthStencilState)
   {
      added->state.depth_stencil = *info.pDepthStencilState;
      added->state.depth_stencil.pNext = nullptr;
   }
   if (rasterizes && (fragment || output) && info.pMultisampleState)
   {
      added->alpha_to_coverage = info.pMultisampleState->alphaToCoverageEnable;
      added->multisample = info.pMultisampleState->rasterizationSamples > VK_SAMPLE_COUNT_1_BIT;
   }
   if (const VkPipelineColorBlendStateCreateInfo* state = rasterizes && output && used.colors ? info.pColorBlendState : nullptr)
   {
      // The pointer is ignored with all of it dynamic
      const bool has_targets = !is_dynamic(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT) || !is_dynamic(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT) || !is_dynamic(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
      for (uint32_t i = 0; has_targets && state->pAttachments && i < state->attachmentCount; i++)
      {
         const VkPipelineColorBlendAttachmentState& target = state->pAttachments[i];
         added->blend.targets.push_back(target);
         for (const uint32_t value : {uint32_t(target.blendEnable != VK_FALSE), uint32_t(target.srcColorBlendFactor), uint32_t(target.dstColorBlendFactor),
                 uint32_t(target.colorBlendOp), uint32_t(target.srcAlphaBlendFactor), uint32_t(target.dstAlphaBlendFactor), uint32_t(target.alphaBlendOp),
                 uint32_t(target.colorWriteMask)})
            hasher.Add(value);
      }
      std::copy_n(state->blendConstants, 4, added->blend_factor.begin());
   }
   const VkPipelineRasterizationStateCreateInfo& rasterization = added->state.rasterization;
   const VkPipelineDepthStencilStateCreateInfo& depth_stencil = added->state.depth_stencil;
   for (const uint32_t value : {uint32_t(added->state.topology), added->state.control_points, uint32_t(rasterization.cullMode), uint32_t(rasterization.polygonMode),
           uint32_t(rasterization.frontFace), uint32_t(rasterization.depthBiasEnable), uint32_t(depth_stencil.depthTestEnable), uint32_t(depth_stencil.depthWriteEnable),
           uint32_t(depth_stencil.depthCompareOp), uint32_t(depth_stencil.stencilTestEnable)})
      hasher.Add(value);
   for (const VkStencilOpState& face : {depth_stencil.front, depth_stencil.back})
   {
      for (const uint32_t value : {uint32_t(face.failOp), uint32_t(face.passOp), uint32_t(face.depthFailOp), uint32_t(face.compareOp)})
         hasher.Add(value);
   }
   added->hash = hasher.Get();
   // Its draws are where Luma may need to leave the pass
   if (objects.restores && added->has_callback && render_pass)
   {
      std::scoped_lock lock(objects.event_passes_mutex);
      objects.event_passes.insert(render_pass->compatibility);
   }
   objects.pipelines.Add(pipeline, std::move(added));
}

void AddPipeline(Objects& objects, VkPipeline pipeline, const VkComputePipelineCreateInfo& info)
{
   auto added = std::make_shared<Pipeline>();
   added->handle = pipeline;
   Hasher hasher;
   AddStage(objects, *added, info.stage, hasher);
   added->hash = hasher.Get();
   objects.pipelines.Add(pipeline, std::move(added));
}

void RemovePipeline(Objects& objects, VkPipeline pipeline)
{
   if (const std::shared_ptr<Pipeline> removed = objects.pipelines.Find(pipeline))
      ReleaseShaders(*removed);
   objects.pipelines.Remove(pipeline);
   objects.ray_pipelines.Remove(pipeline);
}

void AddShaderObject(Objects& objects, VkShaderEXT shader, const VkShaderCreateInfoEXT& info)
{
   auto added = std::make_shared<Pipeline>();
   Hasher hasher;
   // A binary is the driver's: its stage is all that is known
   const bool is_spirv = info.codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT;
   const VkShaderModuleCreateInfo code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .pNext = info.pNext,
      .codeSize = is_spirv ? info.codeSize : 0,
      .pCode = static_cast<const uint32_t*>(info.pCode)};
   AddStage(objects, *added, {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = is_spirv ? &code : info.pNext, .stage = info.stage, .pName = info.pName ? info.pName : ""},
      hasher);
   added->hash = hasher.Get();
   objects.shader_objects.Add(shader, std::move(added));
}

void RemoveShaderObject(Objects& objects, VkShaderEXT shader)
{
   if (const std::shared_ptr<Pipeline> removed = objects.shader_objects.Find(shader))
      ReleaseShaders(*removed);
   objects.shader_objects.Remove(shader);
}

std::shared_ptr<const Pipeline> MakePipeline(std::span<const std::shared_ptr<const Pipeline>> shader_objects)
{
   auto made = std::make_shared<Pipeline>();
   Hasher hasher;
   for (const std::shared_ptr<const Pipeline>& object : shader_objects)
   {
      if (!object)
         continue;
      hasher.Add(object->hash);
      made->stages |= object->stages;
      made->uses_heaps |= object->uses_heaps;
      made->has_callback |= object->has_callback;
      for (size_t stage = 0; stage < object->shaders.size(); stage++)
      {
         if (!object->stages.Has(ShaderStage(stage)))
            continue;
         made->shaders[stage] = object->shaders[stage];
         made->mappings[stage] = object->mappings[stage];
      }
   }
   if (!made->stages.Any())
      return nullptr;
   made->hash = hasher.Get();
   made->state.rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
   made->state.depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
   // Those the command buffer follows
   made->dynamic.Add(std::array{VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_POLYGON_MODE_EXT, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
      VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
      VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT});
   return made;
}
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
