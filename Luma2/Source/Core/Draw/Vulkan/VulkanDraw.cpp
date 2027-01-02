#include <algorithm>
#include <atomic>
#include <cstring>
#include <expected>
#include <format>
#include <map>
#include <mutex>
#include <ranges>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <vector>

#include "DeviceData/DeviceData.hpp"
#include "Draw/Draw.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Game/Game.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "System/JobQueue.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#define LUMA_TRACED(...) __VA_ARGS__
#else
#define LUMA_TRACED(...)
#endif

namespace Luma {
namespace Draw {
namespace Vulkan {
namespace {
namespace Database = Resources::Database;
namespace Vk = Tracking::Vulkan;
using Hooks::Vulkan::DeviceDispatch;
using Shaders::Spirv::Descriptor;
using Shader = std::shared_ptr<const Shaders::CompiledShader>;

template <typename Value>
using Expected = std::expected<Value, std::string>;

struct Pipeline
{
   bool pending = false; // A worker is creating it
   std::string error; // Why there is none
   std::vector<Descriptor> descriptors; // Of its stages, each binding once
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline handle = VK_NULL_HANDLE;
   VkRenderPass render_pass = VK_NULL_HANDLE;
};

// What a pass draws to, as its render pass has it
struct Attachments
{
   std::array<VkFormat, 2> colors = {};
   VkFormat depth = VK_FORMAT_UNDEFINED;
   bool writes_depth = false;
   bool clears = false;

   auto operator<=>(const Attachments&) const = default;
};

// The shaders stay alive with it, so that another one never has their address
struct Key
{
   Shader first; // The vertex shader, or the compute shader
   Shader pixel;
   Attachments attachments;
   VkCompareOp depth_compare = VK_COMPARE_OP_ALWAYS;
   std::array<uint32_t, 8> blend = {};
   bool linear_first = false;
   uint32_t samplers = 0; // A bit per register that has the pass's own

   auto operator<=>(const Key&) const = default;
};

// From SPIR-V's own numbers: what the shader needs the device to have
struct Capabilities
{
   bool read_without_format = false;
   bool write_without_format = false;
   bool sample_shading = false;
};
} // namespace

struct DeviceState
{
   std::shared_mutex lifetime_mutex; // Shared while a worker uses the device
   bool stopped = false; // No worker may use it anymore
   std::mutex mutex; // Never held with another lock but the one above, taken first
   std::map<Key, Pipeline> pipelines;
   std::map<Attachments, VkRenderPass> render_passes;
   std::vector<std::pair<VkSamplerCreateInfo, VkSampler>> all_samplers; // One for an info
   std::array<VkSampler, 2> samplers = {}; // Of them: point, linear
   VkPhysicalDeviceLimits limits = {}; // Zero where they aren't known. Set with the device.
};

namespace {
Capabilities GetCapabilities(const Shaders::Bytecode& bytecode)
{
   constexpr uint32_t SAMPLE_RATE_SHADING = 35;
   constexpr uint32_t STORAGE_IMAGE_READ_WITHOUT_FORMAT = 55;
   constexpr uint32_t STORAGE_IMAGE_WRITE_WITHOUT_FORMAT = 56;
   const std::span words(reinterpret_cast<const uint32_t*>(bytecode.data()), bytecode.size() / sizeof(uint32_t));
   Capabilities capabilities;
   // They come first
   for (size_t i = Shaders::Spirv::HEADER_WORDS; i + 1 < words.size() && (words[i] & 0xFFFF) == Shaders::Spirv::OP_CAPABILITY; i += words[i] >> 16)
   {
      capabilities.read_without_format |= words[i + 1] == STORAGE_IMAGE_READ_WITHOUT_FORMAT;
      capabilities.write_without_format |= words[i + 1] == STORAGE_IMAGE_WRITE_WITHOUT_FORMAT;
      capabilities.sample_shading |= words[i + 1] == SAMPLE_RATE_SHADING;
   }
   return capabilities;
}

VkDescriptorType GetType(Descriptor::Kind kind)
{
   switch (kind)
   {
   case Descriptor::Kind::Sampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
   case Descriptor::Kind::SampledImage: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
   case Descriptor::Kind::StorageImage: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
   case Descriptor::Kind::StorageBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
   case Descriptor::Kind::UniformTexelBuffer: return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
   case Descriptor::Kind::StorageTexelBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
   default: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   }
}

bool IsBuffer(Descriptor::Kind kind)
{
   return kind == Descriptor::Kind::StorageBuffer || kind == Descriptor::Kind::UniformTexelBuffer || kind == Descriptor::Kind::StorageTexelBuffer;
}

// HLSL's uN: DXC gives a StructuredBuffer and a RWStructuredBuffer the same kind of descriptor
bool IsWritten(const Descriptor& descriptor)
{
   return descriptor.kind == Descriptor::Kind::StorageImage || (IsBuffer(descriptor.kind) && descriptor.slot >= Shaders::Compiler::OWN_SPIRV_UAV_SHIFT);
}

// Of the two samplers every pass has
VkSamplerCreateInfo GetSamplerInfo(bool linear)
{
   const VkFilter filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
   return {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = filter,
      .minFilter = filter,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .maxLod = VK_LOD_CLAMP_NONE};
}

bool IsSame(const VkSamplerCreateInfo& a, const VkSamplerCreateInfo& b)
{
   const auto tie = [](const VkSamplerCreateInfo& info) {
      return std::tie(info.flags, info.magFilter, info.minFilter, info.mipmapMode, info.addressModeU, info.addressModeV, info.addressModeW, info.mipLodBias, info.anisotropyEnable,
         info.maxAnisotropy, info.compareEnable, info.compareOp, info.minLod, info.maxLod, info.borderColor, info.unnormalizedCoordinates);
   };
   return tie(a) == tie(b);
}

// With the state's mutex held
VkResult FindSampler(const DeviceDispatch& dispatch, DeviceState& state, const VkSamplerCreateInfo& info, VkSampler& sampler)
{
   const auto found = std::ranges::find_if(state.all_samplers, [&](const auto& other) { return IsSame(other.first, info); });
   if (found != state.all_samplers.end())
   {
      sampler = found->second;
      return VK_SUCCESS;
   }
   const VkResult result = dispatch.functions.CreateSampler(dispatch.device, &info, nullptr, &sampler);
   if (result == VK_SUCCESS)
      state.all_samplers.emplace_back(info, sampler);
   return result;
}

VkResult CreateSamplers(const DeviceDispatch& dispatch, DeviceState& state)
{
   for (size_t i = 0; i < state.samplers.size(); i++)
   {
      if (state.samplers[i] != VK_NULL_HANDLE)
         continue;
      if (const VkResult result = FindSampler(dispatch, state, GetSamplerInfo(i == 1), state.samplers[i]); result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

VkImageLayout GetDepthLayout(bool written)
{
   return written ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
}

VkPipelineDepthStencilStateCreateInfo GetDepthStencil(const Key& key)
{
   return {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = key.attachments.depth != VK_FORMAT_UNDEFINED,
      .depthWriteEnable = key.attachments.writes_depth,
      .depthCompareOp = key.depth_compare};
}

VkResult CreateRenderPass(const DeviceDispatch& dispatch, DeviceState& state, const Attachments& targets, VkRenderPass& render_pass)
{
   if (const auto it = state.render_passes.find(targets); it != state.render_passes.end())
   {
      render_pass = it->second;
      return VK_SUCCESS;
   }
   std::vector<VkAttachmentDescription> attachments;
   std::vector<VkAttachmentReference> references;
   for (const VkFormat format : targets.colors)
   {
      if (format == VK_FORMAT_UNDEFINED)
         break;
      references.push_back({uint32_t(attachments.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
      attachments.push_back({.format = format,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = targets.clears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
   }
   const VkAttachmentReference depth = {uint32_t(attachments.size()), GetDepthLayout(targets.writes_depth)};
   const bool has_depth = targets.depth != VK_FORMAT_UNDEFINED;
   if (has_depth)
   {
      attachments.push_back({.format = targets.depth,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = targets.clears && targets.writes_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = depth.layout,
         .finalLayout = depth.layout});
   }
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = uint32_t(references.size()),
      .pColorAttachments = references.data(),
      .pDepthStencilAttachment = has_depth ? &depth : nullptr};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = 1,
      .pSubpasses = &subpass};
   const VkResult result = dispatch.functions.CreateRenderPass(dispatch.device, &info, nullptr, &render_pass);
   if (result == VK_SUCCESS)
      state.render_passes[targets] = render_pass;
   return result;
}

// With the state locked, except for a compute pipeline once CreateSamplers succeeded. `error` says why the pipeline couldn't be made.
void Create(const DeviceDispatch& dispatch, DeviceState& state, const Key& key, const VkPipelineColorBlendAttachmentState& blend, Pipeline& pipeline)
{
   const bool compute = !key.pixel;
   const std::array shaders = {key.first.get(), key.pixel.get()};
   std::array<std::optional<Shaders::Spirv::Module>, 2> modules;
   for (size_t i = 0; i < shaders.size() && shaders[i]; i++)
   {
      modules[i] = Shaders::Spirv::Reflect(shaders[i]->bytecode);
      if (!modules[i])
      {
         pipeline.error = "the shader couldn't be read";
         return;
      }
      if (!shaders[i]->unknown_resource.empty())
      {
         pipeline.error = std::format("\"{}\", which it reads in Luma's descriptor set, isn't a resource of Luma's", shaders[i]->unknown_resource);
         return;
      }
      const Capabilities needed = GetCapabilities(shaders[i]->bytecode);
      if ((needed.read_without_format && !dispatch.creation.storage_read_without_format) || (needed.write_without_format && !dispatch.creation.storage_write_without_format))
      {
         pipeline.error = "the device can't use storage images without their format in the shader";
         return;
      }
      if (needed.sample_shading && !dispatch.creation.sample_rate_shading)
      {
         pipeline.error = "the device can't shade each sample";
         return;
      }
      for (const Descriptor& descriptor : modules[i]->descriptors)
      {
         if (descriptor.kind == Descriptor::Kind::Other || descriptor.array || (descriptor.space != 0 && descriptor.space != Resources::Bindings::VULKAN_SET))
         {
            pipeline.error = std::format("\"{}\" is a kind of resource or a space Luma's passes don't bind", descriptor.name);
            return;
         }
         if (!compute && IsWritten(descriptor) && (i == 0 || !dispatch.creation.pixel_shader_writes))
         {
            pipeline.error = std::format("the {} shader writes \"{}\", which {}", i == 0 ? "vertex" : "pixel", descriptor.name, i == 0 ? "only the pixel shader can" : "the device can't");
            return;
         }
         const auto same = std::ranges::find_if(pipeline.descriptors, [&](const Descriptor& other) { return other.space == descriptor.space && other.slot == descriptor.slot; });
         if (same == pipeline.descriptors.end())
            pipeline.descriptors.push_back(descriptor);
      }
   }
   for (const Descriptor::Kind kind : {Descriptor::Kind::StorageBuffer, Descriptor::Kind::UniformTexelBuffer, Descriptor::Kind::StorageTexelBuffer})
   {
      if (std::ranges::count(pipeline.descriptors, kind, &Descriptor::kind) > Resources::Vulkan::CommandArena::MAX_SET_BUFFERS)
      {
         pipeline.error = std::format("its shaders have more than {} buffers of a kind", Resources::Vulkan::CommandArena::MAX_SET_BUFFERS);
         return;
      }
   }
   const auto* luma_sets = Shaders::Variants::Vulkan::GetLumaSets(dispatch);
   if (!luma_sets || !luma_sets->HasTextures())
   {
      pipeline.error = "the device can't have Luma's descriptor set";
      return;
   }
   const auto fail = [&](std::string_view function, VkResult result) { pipeline.error = std::format("{} failed ({})", function, int32_t(result)); };
   if (const VkResult result = CreateSamplers(dispatch, state); result != VK_SUCCESS)
      return fail("vkCreateSampler", result);

   std::vector<VkDescriptorSetLayoutBinding> bindings;
   for (const Descriptor& descriptor : pipeline.descriptors)
   {
      if (descriptor.space != 0)
         continue;
      VkDescriptorSetLayoutBinding& binding = bindings.emplace_back(VkDescriptorSetLayoutBinding{.binding = descriptor.slot,
         .descriptorType = GetType(descriptor.kind),
         .descriptorCount = 1,
         .stageFlags = VkShaderStageFlags(compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)});
      if (descriptor.kind != Descriptor::Kind::Sampler)
         continue;
      const uint32_t index = descriptor.slot - Shaders::Compiler::OWN_SPIRV_SAMPLER_SHIFT;
      if (key.samplers & (1u << index))
         continue;
      if (index >= state.samplers.size())
      {
         pipeline.error = std::format("\"{}\" isn't one of the two samplers Luma's passes have, nor one of the pass's own", descriptor.name);
         return;
      }
      binding.pImmutableSamplers = &state.samplers[key.linear_first ? 1 - index : index];
   }
   const VkDescriptorSetLayoutCreateInfo set_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
   if (const VkResult result = dispatch.functions.CreateDescriptorSetLayout(dispatch.device, &set_info, nullptr, &pipeline.set_layout); result != VK_SUCCESS)
      return fail("vkCreateDescriptorSetLayout", result);
   std::array<VkDescriptorSetLayout, Resources::Bindings::VULKAN_SET + 1> layouts;
   layouts.fill(luma_sets->GetEmptyLayout());
   layouts.front() = pipeline.set_layout;
   layouts.back() = luma_sets->GetLayout();
   const VkPipelineLayoutCreateInfo layout_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = uint32_t(layouts.size()), .pSetLayouts = layouts.data()};
   if (const VkResult result = dispatch.functions.CreatePipelineLayout(dispatch.device, &layout_info, nullptr, &pipeline.layout); result != VK_SUCCESS)
      return fail("vkCreatePipelineLayout", result);
   if (!compute)
   {
      if (const VkResult result = CreateRenderPass(dispatch, state, key.attachments, pipeline.render_pass); result != VK_SUCCESS)
         return fail("vkCreateRenderPass", result);
   }

   std::vector<VkPipelineShaderStageCreateInfo> stages;
   VkResult result = VK_SUCCESS;
   for (size_t i = 0; i < shaders.size() && shaders[i] && result == VK_SUCCESS; i++)
   {
      const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = shaders[i]->bytecode.size(),
         .pCode = reinterpret_cast<const uint32_t*>(shaders[i]->bytecode.data())};
      VkPipelineShaderStageCreateInfo& stage = stages.emplace_back(VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = compute ? VK_SHADER_STAGE_COMPUTE_BIT : (i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT),
         .pName = modules[i]->entry_point.c_str()});
      result = dispatch.functions.CreateShaderModule(dispatch.device, &info, nullptr, &stage.module);
   }
   if (result == VK_SUCCESS && compute)
   {
      const VkComputePipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = stages.front(), .layout = pipeline.layout};
      result = dispatch.functions.CreateComputePipelines(dispatch.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline.handle);
   }
   else if (result == VK_SUCCESS)
   {
      const VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      const VkPipelineInputAssemblyStateCreateInfo input_assembly = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP}; // Of 3 vertices too
      const VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
      const VkPipelineRasterizationStateCreateInfo rasterization = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL,
         .cullMode = VK_CULL_MODE_NONE,
         .lineWidth = 1.f};
      const VkPipelineMultisampleStateCreateInfo multisample = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      const VkPipelineDepthStencilStateCreateInfo depth_stencil = GetDepthStencil(key);
      // The second target's is the same: not every device can have two
      const std::array blends = {blend, blend};
      const VkPipelineColorBlendStateCreateInfo color_blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = uint32_t(std::ranges::count_if(key.attachments.colors, [](VkFormat format) { return format != VK_FORMAT_UNDEFINED; })),
         .pAttachments = blends.data()};
      constexpr std::array DYNAMIC = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      const VkPipelineDynamicStateCreateInfo dynamic = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = uint32_t(DYNAMIC.size()), .pDynamicStates = DYNAMIC.data()};
      const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .stageCount = uint32_t(stages.size()),
         .pStages = stages.data(),
         .pVertexInputState = &vertex_input,
         .pInputAssemblyState = &input_assembly,
         .pViewportState = &viewport,
         .pRasterizationState = &rasterization,
         .pMultisampleState = &multisample,
         .pDepthStencilState = &depth_stencil,
         .pColorBlendState = &color_blend,
         .pDynamicState = &dynamic,
         .layout = pipeline.layout,
         .renderPass = pipeline.render_pass};
      result = dispatch.functions.CreateGraphicsPipelines(dispatch.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline.handle);
   }
   for (const VkPipelineShaderStageCreateInfo& stage : stages)
      dispatch.functions.DestroyShaderModule(dispatch.device, stage.module, nullptr);
   if (result != VK_SUCCESS)
      fail("the pipeline's creation", result);
}

// Valid as long as the device
Expected<const Pipeline*> GetPipeline(const DeviceDispatch& dispatch, const Key& key, const VkPipelineColorBlendAttachmentState& blend)
{
   DeviceState& state = *dispatch.draw;
   std::scoped_lock lock(state.mutex);
   const auto [it, is_new] = state.pipelines.try_emplace(key);
   if (is_new)
      Create(dispatch, state, key, blend, it->second);
   if (it->second.pending || !it->second.error.empty()) // Nothing to log while it's being created
      return std::unexpected(it->second.error);
   return &it->second;
}

// Worker thread. The entry is there, and pending.
void CreateCompute(const DeviceDispatch& dispatch, const Key& key)
{
   DeviceState& state = *dispatch.draw;
   std::shared_lock lifetime(state.lifetime_mutex);
   if (state.stopped)
      return;
   Hooks::Scope::Guard scope;
   VkResult result = VK_SUCCESS;
   {
      std::scoped_lock lock(state.mutex);
      result = CreateSamplers(dispatch, state);
   }
   Pipeline created;
   if (result == VK_SUCCESS)
      Create(dispatch, state, key, OPAQUE_BLEND, created); // Not locked, or the other passes would wait for the driver
   else
      created.error = std::format("vkCreateSampler failed ({})", int32_t(result));
   std::scoped_lock lock(state.mutex);
   state.pipelines[key] = std::move(created);
}

struct Recorded
{
   const DeviceDispatch* dispatch = nullptr;
   Vk::CommandBuffer* command_buffer = nullptr;
   Resources::Vulkan::CommandArena* arena = nullptr;
};

// Where Luma's passes can be recorded, and what the game had bound can be brought back
Expected<Recorded> Find(VkCommandBuffer command_buffer, VkPipelineBindPoint pass_point)
{
   const DeviceDispatch* dispatch = command_buffer ? Hooks::Vulkan::FindDeviceCached(command_buffer) : nullptr;
   Vk::CommandBuffer* recorded = dispatch && dispatch->objects ? Vk::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   if (!recorded || !dispatch->draw || !dispatch->textures)
      return std::unexpected("Luma doesn't follow the command buffer");
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      if (std::string error = Vk::GetRestoreError(*dispatch->objects, *recorded, bind_point); !error.empty())
         return std::unexpected(std::format("the game's state couldn't be restored: {}", error));
   }
   if (std::string error = Vk::GetPassError(*recorded, pass_point); !error.empty())
      return std::unexpected(std::move(error));
   Resources::Vulkan::CommandArena* arena = Database::Vulkan::GetArena(*dispatch, *recorded);
   if (!arena)
      return std::unexpected("the device is gone");
   return Recorded{dispatch, recorded, arena};
}

// A view of the depth alone has its stencil moved too, unless one of the layouts is of one of them
VkImageSubresourceRange GetMovedRange(const Image& image, VkImageLayout from, VkImageLayout to)
{
   VkImageSubresourceRange range = image.range;
   if (range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT || range.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT)
   {
      const VkImageAspectFlagBits aspect = VkImageAspectFlagBits(range.aspectMask);
      range.aspectMask = Vk::GetMovedAspects(image.format, from, aspect) & Vk::GetMovedAspects(image.format, to, aspect);
   }
   return range;
}

// The parts of `range` that aren't in `taken`
std::vector<VkImageSubresourceRange> Subtract(VkImageSubresourceRange range, const VkImageSubresourceRange& taken)
{
   std::vector<VkImageSubresourceRange> rest;
   if (const VkImageAspectFlags aspects = range.aspectMask & ~taken.aspectMask)
      rest.push_back({aspects, range.baseMipLevel, range.levelCount, range.baseArrayLayer, range.layerCount});
   range.aspectMask &= taken.aspectMask;
   // Before, in and after it: what is in it goes on to the next one
   const auto cut = [&](uint32_t VkImageSubresourceRange::* base, uint32_t VkImageSubresourceRange::* count) {
      const uint32_t end = range.*base + range.*count;
      const uint32_t first = std::clamp(taken.*base, range.*base, end), last = std::clamp(taken.*base + taken.*count, first, end);
      for (const auto& [from, to] : {std::pair(range.*base, first), std::pair(last, end)})
      {
         if (range.aspectMask == 0 || from == to)
            continue;
         rest.push_back(range);
         rest.back().*base = from;
         rest.back().*count = to - from;
      }
      range.*base = first;
      range.*count = last - first;
   };
   cut(&VkImageSubresourceRange::baseMipLevel, &VkImageSubresourceRange::levelCount);
   if (range.levelCount > 0)
      cut(&VkImageSubresourceRange::baseArrayLayer, &VkImageSubresourceRange::layerCount);
   return rest;
}

// Moves to other layouts, together
class Barriers
{
public:
   void Add(const Image& image, VkImageLayout from, VkImageLayout to)
   {
      if (from == to)
         return;
      // What a pass reads twice moves once
      std::vector<VkImageSubresourceRange> ranges = {GetMovedRange(image, from, to)};
      for (const VkImageMemoryBarrier& barrier : barriers)
      {
         if (barrier.image != image.image)
            continue;
         std::vector<VkImageSubresourceRange> left;
         for (const VkImageSubresourceRange& range : ranges)
            left.append_range(Subtract(range, barrier.subresourceRange));
         ranges = std::move(left);
      }
      for (const VkImageSubresourceRange& range : ranges)
         barriers.push_back(Vk::GetMoveBarrier(image.image, range, from, to));
   }

   // The other way
   Barriers GetReversed() const
   {
      Barriers reversed = *this;
      for (VkImageMemoryBarrier& barrier : reversed.barriers)
         std::swap(barrier.oldLayout, barrier.newLayout);
      return reversed;
   }

   // Everything before is done and visible to everything after
   void Record(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer) const { Vk::Synchronize(dispatch, command_buffer, barriers); }

private:
   std::vector<VkImageMemoryBarrier> barriers;
};

bool SameSubresource(const Image& a, const Image& b)
{
   return a.image == b.image && a.range.baseMipLevel < b.range.baseMipLevel + b.range.levelCount && b.range.baseMipLevel < a.range.baseMipLevel + a.range.levelCount &&
      a.range.baseArrayLayer < b.range.baseArrayLayer + b.range.layerCount && b.range.baseArrayLayer < a.range.baseArrayLayer + a.range.layerCount;
}

// The descriptor sets of a pass, and the layouts its images have to be in for it
struct Bound
{
   VkDescriptorSet set = VK_NULL_HANDLE;
   VkDescriptorSet luma_set = VK_NULL_HANDLE;
   Barriers barriers;
#if DEVELOPMENT
   Trace::Vulkan::LumaPass traced; // What the shaders read and write, while the dev tools look
#endif
};

#if DEVELOPMENT
using Trace::Readback::ViewKind;

bool IsTraced()
{
   return Trace::Capture::IsRecording() || Trace::Readback::IsArmed() || Trace::DebugDraw::IsActive();
}

// The sampler of the pass's register, null for one Luma doesn't know
std::shared_ptr<const Vk::Sampler> DescribeSampler(const DeviceDispatch& dispatch, const Inputs& inputs, uint32_t index)
{
   const VkSampler handle = index < inputs.samplers.size() ? inputs.samplers[index] : VkSampler(VK_NULL_HANDLE);
   if (handle == VK_NULL_HANDLE)
      return Vk::MakeSampler(GetSamplerInfo((index == 0) == inputs.linear_first));
   DeviceState& state = *dispatch.draw;
   std::scoped_lock lock(state.mutex);
   const auto own = std::ranges::find(state.all_samplers, handle, &std::pair<VkSamplerCreateInfo, VkSampler>::second);
   return own != state.all_samplers.end() ? Vk::MakeSampler(own->first) : dispatch.objects->samplers.Find(handle);
}
#endif

// What a pass writes
struct Written
{
   std::span<const Image> targets;
   const DepthTarget* depth = nullptr;
   std::span<const Image> outputs;
   std::span<const BufferBinding> buffers;
};

bool Overlaps(const Buffer& a, const Buffer& b)
{
   return a.buffer == b.buffer && a.offset < b.offset + b.size && b.offset < a.offset + a.size;
}

// The buffer of the pass for a shader's descriptor, checked: what the driver wouldn't refuse is undefined
Expected<BufferBinding> FindBuffer(const DeviceDispatch& dispatch, const Descriptor& descriptor, std::span<const BufferBinding> read, std::span<const BufferBinding> written)
{
   const auto fail = [&](std::string_view reason) { return std::unexpected(std::format("the buffer for \"{}\" {}", descriptor.name, reason)); };
   const bool is_written = IsWritten(descriptor);
   const std::span<const BufferBinding> bindings = is_written ? written : read;
   const auto found = std::ranges::find(bindings, descriptor.slot - (is_written ? Shaders::Compiler::OWN_SPIRV_UAV_SHIFT : 0), &BufferBinding::slot);
   if (found == bindings.end() || found->buffer.buffer == VK_NULL_HANDLE)
      return std::unexpected(std::format("the pass has no buffer for \"{}\"", descriptor.name));
   BufferBinding binding = *found;
   Buffer& buffer = binding.buffer;
   if (buffer.size == 0 || buffer.size == VK_WHOLE_SIZE)
      return fail("has no size");
   if (!is_written && std::ranges::any_of(written, [&](const BufferBinding& other) { return Overlaps(other.buffer, buffer); }))
      return fail("is also written by the pass");
   const bool typed = descriptor.kind != Descriptor::Kind::StorageBuffer;
   const bool storage = descriptor.kind == Descriptor::Kind::StorageTexelBuffer;
   if (const std::shared_ptr<const Vk::Buffer> tracked = dispatch.objects->buffers.Find(buffer.buffer))
   {
      if (buffer.offset > tracked->size || buffer.size > tracked->size - buffer.offset)
         return fail("ends before the part the pass has of it");
      const VkBufferUsageFlags usage = !typed ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : (storage ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT);
      // Without any the game gave the 64 bit ones, which aren't followed
      if (tracked->usage != 0 && !(tracked->usage & usage))
         return fail("wasn't created to be one");
   }
   const VkPhysicalDeviceLimits& limits = dispatch.draw->limits;
   const VkDeviceSize alignment = typed ? limits.minTexelBufferOffsetAlignment : limits.minStorageBufferOffsetAlignment;
   if (alignment > 0 && buffer.offset % alignment != 0)
      return fail(std::format("starts at {}, and the device needs a multiple of {}", buffer.offset, alignment));
   if (!typed && limits.maxStorageBufferRange > 0 && buffer.size > limits.maxStorageBufferRange)
      return fail("is larger than the device can bind");
   if (!typed)
      return binding;
   using Numeric = Descriptor::Numeric;
   const Numeric numeric =
      Luma::Utils::Format::Vulkan::IsUint(binding.format) ? Numeric::Uint : (Luma::Utils::Format::Vulkan::IsSint(binding.format) ? Numeric::Int : Numeric::Float);
   const uint32_t texel_size = Luma::Utils::Format::DXGI::GetBitsPerPixel(Luma::Utils::Format::Vulkan::ToDXGI(binding.format)) / 8;
   if (texel_size == 0)
      return fail("has no format of texels");
   if (numeric != descriptor.numeric)
      return fail("has another kind of numbers than the shader: floats, or integers with or without a sign");
   VkFormatProperties properties = {};
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device); instance && instance->get_physical_device_format_properties)
      instance->get_physical_device_format_properties(dispatch.physical_device, binding.format, &properties);
   if (!(properties.bufferFeatures & (storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)))
      return fail(std::format("has a format the device can't have there (VkFormat {})", uint32_t(binding.format)));
   buffer.size = buffer.size / texel_size * texel_size;
   if (buffer.size == 0 || (limits.maxTexelBufferElements > 0 && buffer.size / texel_size > limits.maxTexelBufferElements))
      return fail("has no texel, or more than the device can bind");
   return binding;
}

Expected<Bound> Bind(const Recorded& recorded, const Pipeline& pipeline, const Inputs& inputs, const Written& written, const Database::CustomData& custom)
{
   const DeviceDispatch& dispatch = *recorded.dispatch;
   Bound bound;
   std::vector<VkWriteDescriptorSet> writes;
   std::vector<VkDescriptorImageInfo> images;
   std::vector<VkDescriptorBufferInfo> buffers;
   std::vector<VkBufferView> buffer_views;
   images.reserve(pipeline.descriptors.size());
   buffers.reserve(pipeline.descriptors.size());
   buffer_views.reserve(pipeline.descriptors.size());
   std::vector<Resources::LumaCBuffers::Vulkan::TextureBinding> textures;
   LUMA_TRACED(const bool is_traced = IsTraced();)
   const auto read = [&](const Image& image, const Descriptor& descriptor) -> Expected<VkDescriptorImageInfo> {
      if (image.layout == VK_IMAGE_LAYOUT_UNDEFINED)
         return std::unexpected(std::format("the layout of the game's image for \"{}\" isn't known", descriptor.name));
      const auto is_same = [&](const Image& other) { return SameSubresource(other, image); };
      if (std::ranges::any_of(written.targets, is_same) || std::ranges::any_of(written.outputs, is_same) || (written.depth && written.depth->write && is_same(written.depth->image)))
         return std::unexpected(std::format("\"{}\" is also written by the pass", descriptor.name));
      const Expected<VkImageView> view = Database::Vulkan::GetView(*recorded.arena, image, descriptor);
      if (!view)
         return std::unexpected(view.error());
      // One that is tested meanwhile has a single layout for both
      const bool is_tested = written.depth && !written.depth->write && written.depth->image.image == image.image;
      const VkImageLayout layout = is_tested ? GetDepthLayout(false) : (Database::Vulkan::IsReadable(image.layout) ? image.layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      bound.barriers.Add(image, image.layout, layout);
      Database::Vulkan::Reference(recorded.command_buffer->handle, image.object);
      LUMA_TRACED(if (is_traced) bound.traced.views.push_back({ViewKind::ShaderResource, descriptor.space, descriptor.slot, image, descriptor.name});)
      return VkDescriptorImageInfo{.imageView = *view, .imageLayout = layout};
   };
   for (const Descriptor& descriptor : pipeline.descriptors)
   {
      if (descriptor.kind == Descriptor::Kind::Sampler && descriptor.space == 0)
      {
         const uint32_t index = descriptor.slot - Shaders::Compiler::OWN_SPIRV_SAMPLER_SHIFT;
         LUMA_TRACED(if (is_traced) bound.traced.samplers.push_back({index, DescribeSampler(dispatch, inputs, index)});)
         if (index < inputs.samplers.size() && inputs.samplers[index] != VK_NULL_HANDLE)
         {
            writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               .dstBinding = descriptor.slot,
               .descriptorCount = 1,
               .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
               .pImageInfo = &images.emplace_back(VkDescriptorImageInfo{.sampler = inputs.samplers[index]})});
         }
         continue;
      }
      if (descriptor.space == Resources::Bindings::VULKAN_SET)
      {
         if (descriptor.kind != Descriptor::Kind::SampledImage)
            continue;
         const uint64_t name = Utils::Hash::Name(descriptor.name);
         const auto named = std::ranges::find(inputs.named, name, &NamedImage::entry);
         Image image = named != inputs.named.end() ? named->image : Image();
         if (!image)
            image = Database::Vulkan::FindResource(dispatch, *recorded.command_buffer, name);
         if (image)
         {
            const Expected<VkDescriptorImageInfo> info = read(image, descriptor);
            if (!info)
               return std::unexpected(info.error());
            textures.push_back({descriptor.slot, info->imageView, info->imageLayout});
            continue;
         }
         const std::optional<uint32_t> entry = Database::Find(name);
         const Expected<Resources::LumaCBuffers::Vulkan::TextureBinding> texture =
            entry ? Database::Vulkan::GetTextureBinding(dispatch, *recorded.command_buffer, *entry, descriptor)
                  : std::unexpected(std::format("\"{}\" isn't a texture of Luma's", descriptor.name));
         if (!texture)
            return std::unexpected(texture.error());
         textures.push_back(*texture);
         LUMA_TRACED(if (is_traced) bound.traced.views.push_back({ViewKind::ShaderResource, descriptor.space, descriptor.slot, Database::Vulkan::FindResource(dispatch, *recorded.command_buffer, name), descriptor.name});)
         continue;
      }
      VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = descriptor.slot, .descriptorCount = 1, .descriptorType = GetType(descriptor.kind)};
      if (descriptor.kind == Descriptor::Kind::UniformBuffer)
      {
         if (inputs.constants.empty() || descriptor.slot != Shaders::Compiler::OWN_SPIRV_CBUFFER_SHIFT + inputs.constants_register)
            return std::unexpected(std::format("the pass has no constants for \"{}\"", descriptor.name));
         const Resources::Vulkan::Constants memory = recorded.arena->AllocateConstants(inputs.constants.size());
         if (!memory.data)
            return std::unexpected("there is no memory for its constants");
         std::memcpy(memory.data, inputs.constants.data(), inputs.constants.size());
         write.pBufferInfo = &buffers.emplace_back(memory.buffer, memory.offset, inputs.constants.size());
      }
      else if (IsBuffer(descriptor.kind))
      {
         const Expected<BufferBinding> binding = FindBuffer(dispatch, descriptor, inputs.buffers, written.buffers);
         if (!binding)
            return std::unexpected(binding.error());
         const Buffer& buffer = binding->buffer;
         if (descriptor.kind == Descriptor::Kind::StorageBuffer)
            write.pBufferInfo = &buffers.emplace_back(buffer.buffer, buffer.offset, buffer.size);
         else
         {
            const VkBufferView view = recorded.arena->CreateView(VkBufferViewCreateInfo{
               .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buffer.buffer, .format = binding->format, .offset = buffer.offset, .range = buffer.size});
            if (view == VK_NULL_HANDLE)
               return std::unexpected(std::format("the driver refused the view of the buffer for \"{}\"", descriptor.name));
            write.pTexelBufferView = &buffer_views.emplace_back(view);
         }
         LUMA_TRACED(if (is_traced) bound.traced.views.push_back({.kind = IsWritten(descriptor) ? ViewKind::UnorderedAccess : ViewKind::ShaderResource, .slot = binding->slot, .role = descriptor.name, .buffer = buffer, .format = binding->format});)
      }
      else if (descriptor.kind == Descriptor::Kind::StorageImage)
      {
         const uint32_t slot = descriptor.slot - Shaders::Compiler::OWN_SPIRV_UAV_SHIFT;
         if (slot >= written.outputs.size() || !written.outputs[slot])
            return std::unexpected(std::format("the pass has no output for \"{}\"", descriptor.name));
         Image output = written.outputs[slot];
         if (output.layout == VK_IMAGE_LAYOUT_UNDEFINED)
            return std::unexpected(std::format("the layout of the game's image for \"{}\" isn't known", descriptor.name));
         output.range.levelCount = 1;
         const Expected<VkImageView> view = Database::Vulkan::GetView(*recorded.arena, output, descriptor);
         if (!view)
            return std::unexpected(view.error());
         bound.barriers.Add(output, output.layout, VK_IMAGE_LAYOUT_GENERAL);
         Database::Vulkan::Reference(recorded.command_buffer->handle, output.object);
         LUMA_TRACED(if (is_traced) bound.traced.views.push_back({ViewKind::UnorderedAccess, 0, slot, output, descriptor.name});)
         write.pImageInfo = &images.emplace_back(VkDescriptorImageInfo{.imageView = *view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL});
      }
      else
      {
         const Image source = descriptor.slot < inputs.sources.size() && inputs.sources[descriptor.slot] ? inputs.sources[descriptor.slot] : Database::Vulkan::GetZero(dispatch, descriptor);
         if (!source)
            return std::unexpected(std::format("a texture of zero for \"{}\" couldn't be made", descriptor.name));
         const Expected<VkDescriptorImageInfo> info = read(source, descriptor);
         if (!info)
            return std::unexpected(info.error());
         write.pImageInfo = &images.emplace_back(*info);
      }
      writes.push_back(write);
   }

   const auto* luma_sets = Shaders::Variants::Vulkan::GetLumaSets(dispatch);
   bound.set = recorded.arena->AllocateSet(pipeline.set_layout);
   bound.luma_set = recorded.arena->AllocateSet(luma_sets->GetLayout());
   constexpr size_t ALIGNMENT = 256;
   constexpr size_t DATA_OFFSET = (Resources::LumaCBuffers::SETTINGS_SIZE + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
   const Resources::Vulkan::Constants cbuffers = recorded.arena->AllocateConstants(DATA_OFFSET + Resources::LumaCBuffers::DATA_SIZE);
   if (bound.set == VK_NULL_HANDLE || bound.luma_set == VK_NULL_HANDLE || !cbuffers.data)
      return std::unexpected("there is no memory for its descriptors");
   const Database::WriteTarget target = {.device = Device(dispatch.device), .device_data = Devices::Find(dispatch.device)};
   Resources::LumaCBuffers::WriteSettings({cbuffers.data, Resources::LumaCBuffers::SETTINGS_SIZE}, custom, target);
   Resources::LumaCBuffers::WriteData({cbuffers.data + DATA_OFFSET, Resources::LumaCBuffers::DATA_SIZE}, custom, target);
   luma_sets->Write(bound.luma_set, {.buffer = cbuffers.buffer, .settings_offset = cbuffers.offset, .data_offset = cbuffers.offset + DATA_OFFSET}, textures);
   for (VkWriteDescriptorSet& write : writes)
      write.dstSet = bound.set;
   if (!writes.empty())
      dispatch.functions.UpdateDescriptorSets(dispatch.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
#if DEVELOPMENT
   bound.traced.constants = inputs.constants;
   bound.traced.constants_register = inputs.constants_register;
   bound.traced.settings = {cbuffers.data, Resources::LumaCBuffers::SETTINGS_SIZE};
   bound.traced.data = {cbuffers.data + DATA_OFFSET, Resources::LumaCBuffers::DATA_SIZE};
#endif
   return bound;
}

// Out of the game's pass, with the pipeline and the sets bound and the images in their layouts
void Begin(const Recorded& recorded, const Pipeline& pipeline, const Bound& bound, const Barriers& barriers, VkPipelineBindPoint bind_point)
{
   const DeviceDispatch& dispatch = *recorded.dispatch;
   const VkCommandBuffer handle = recorded.command_buffer->handle;
   Vk::Leave(dispatch, *recorded.command_buffer);
   recorded.command_buffer->state.clobbered[bind_point] = true;
   barriers.Record(dispatch, handle);
   dispatch.functions.CmdBindPipeline(handle, bind_point, pipeline.handle);
   dispatch.functions.CmdBindDescriptorSets(handle, bind_point, pipeline.layout, 0, 1, &bound.set, 0, nullptr);
   dispatch.functions.CmdBindDescriptorSets(handle, bind_point, pipeline.layout, Resources::Bindings::VULKAN_SET, 1, &bound.luma_set, 0, nullptr);
}

// The compiled shaders of the names, of `generation` if there is one
Expected<std::array<Shader, 2>> FindShaders(const DeviceDispatch& dispatch, std::array<uint64_t, 2> names, std::optional<uint64_t> generation)
{
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(dispatch.device);
   if (!store)
      return std::unexpected("the device has no shaders");
   if (generation && Database::GetGeneration(*store) != *generation)
      return std::unexpected(std::string());
   std::array<Shader, 2> shaders;
   for (size_t i = 0; i < names.size() && names[i]; i++)
   {
      const std::optional<uint32_t> index = Database::Find(names[i]);
      if (!index || Database::Get(*index).kind != Database::Kind::Shader)
         return std::unexpected("a shader isn't registered");
      shaders[i] = Database::GetShader(*store, *index).compiled;
      // While they are being built too: nothing to log
      if (!shaders[i])
         return std::unexpected(std::string());
   }
   return shaders;
}

#if DEVELOPMENT
// After the pass, whose images are back in their layouts: the dev tools read and show it by its name
void RecordTrace(const Recorded& recorded, Trace::Vulkan::LumaPass& pass, std::span<const Image> sources)
{
   Validation::Vulkan::RecordPass(recorded.command_buffer->handle, pass.name); // For the report of a lost device, whether anything looks or not
   if (!IsTraced())
      return;
   Trace::Vulkan::RecordLumaPass(*recorded.dispatch, recorded.command_buffer->handle, pass);
   if (!Trace::Readback::IsArmed() && !Trace::DebugDraw::IsActive())
      return;
   std::vector<Trace::Readback::Vulkan::PassView> views;
   for (const Trace::Vulkan::LumaPass::View& view : pass.views)
   {
      views.push_back({view.kind, view.slot, &view.image, view.space, view.buffer, view.format});
      if (view.kind == ViewKind::Depth && (view.image.range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT))
         views.push_back({ViewKind::Stencil, view.slot, &view.image});
   }
   // Those its shader doesn't read too
   for (uint32_t i = 0; i < sources.size(); i++)
      views.push_back({ViewKind::ShaderResource, i, &sources[i]});
   Trace::Readback::Vulkan::ReadAfterPass(*recorded.dispatch, *recorded.command_buffer, pass.name, views);
   if (Trace::DebugDraw::IsActive())
      Trace::DebugDraw::Vulkan::CaptureLumaPass(*recorded.dispatch, *recorded.command_buffer, pass.name, views);
}
#endif

// Which registers have a sampler of the pass's own
uint32_t GetSamplerSlots(const Inputs& inputs)
{
   constexpr size_t REGISTERS = Shaders::Compiler::OWN_SPIRV_UAV_SHIFT - Shaders::Compiler::OWN_SPIRV_SAMPLER_SHIFT;
   static_assert(REGISTERS <= 32);
   uint32_t slots = 0;
   for (size_t i = 0; i < std::min(inputs.samplers.size(), REGISTERS); i++)
      slots |= uint32_t(inputs.samplers[i] != VK_NULL_HANDLE) << i;
   return slots;
}

// What's written of each output
void LimitToFirstMip(std::span<Image> outputs)
{
   for (Image& output : outputs)
      output.range.levelCount = std::min(output.range.levelCount, 1u);
}

Expected<void> TryDraw(VkCommandBuffer command_buffer, const FullscreenPass& pass, [[maybe_unused]] std::string_view name)
{
   const Expected<Recorded> recorded = Find(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS);
   if (!recorded)
      return std::unexpected(recorded.error());
   const DeviceDispatch& dispatch = *recorded->dispatch;
   if (std::ranges::contains(dispatch.creation.compute_families, recorded->command_buffer->queue_family))
      return std::unexpected("the command buffer is for a queue without graphics");
   const Expected<std::array<Shader, 2>> shaders = FindShaders(dispatch, {pass.vertex_shader, pass.pixel_shader}, pass.expected_generation);
   if (!shaders)
      return std::unexpected(shaders.error());
   std::vector<Image> targets;
   DepthTarget depth = pass.depth;
   if (pass.target)
      targets.push_back(pass.target);
   if (pass.second_target)
      targets.push_back(pass.second_target);
   if (!pass.target && (pass.second_target || !depth.image))
      return std::unexpected("the pass has no target");
   const VkExtent3D size = pass.target ? pass.target.GetSize() : depth.image.GetSize();
   const auto get_view = [&](const Image& image, const void* chain) {
      const Resources::Allocator::Vulkan::ViewDesc desc = {.format = image.format, .range = image.range};
      if (image.object)
         return image.object->GetView(desc);
      return recorded->arena->CreateView({.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .pNext = chain,
         .image = image.image,
         .viewType = desc.type,
         .format = desc.format,
         .subresourceRange = desc.range});
   };
   std::vector<VkImageView> views;
   Key key = {.first = (*shaders)[0], .pixel = (*shaders)[1], .linear_first = true, .samplers = GetSamplerSlots(pass.inputs)};
   for (Image& target : targets)
   {
      const VkExtent3D target_size = target.GetSize();
      if (!(target.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || target.type != VK_IMAGE_TYPE_2D || target.samples != VK_SAMPLE_COUNT_1_BIT ||
         target.layout == VK_IMAGE_LAYOUT_UNDEFINED || target_size.width != size.width || target_size.height != size.height)
         return std::unexpected("a target isn't a 2D color target without samples, of a known layout and the same size as the other");
      target.range.levelCount = 1;
      target.range.layerCount = 1;
      // The game has the image's sRGB view only as that of a color target too: shaders can't write sRGB
      const VkImageViewUsageCreateInfo usage = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
      const bool is_limited = (target.usage & VK_IMAGE_USAGE_STORAGE_BIT) && Luma::Utils::Format::Vulkan::IsSrgb(target.format);
      const VkImageView view = get_view(target, is_limited ? &usage : nullptr);
      if (view == VK_NULL_HANDLE)
         return std::unexpected("the driver refused a target's view");
      key.attachments.colors[views.size()] = target.format;
      views.push_back(view);
   }
   if (Image& image = depth.image)
   {
      const VkImageAspectFlags aspects = Luma::Utils::Format::Vulkan::GetAspects(image.format);
      const VkExtent3D depth_size = image.GetSize();
      if (!(aspects & VK_IMAGE_ASPECT_DEPTH_BIT) || !(image.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) || image.type != VK_IMAGE_TYPE_2D || image.samples != VK_SAMPLE_COUNT_1_BIT ||
         image.layout == VK_IMAGE_LAYOUT_UNDEFINED || depth_size.width != size.width || depth_size.height != size.height)
         return std::unexpected("the depth target isn't a 2D depth target without samples, of a known layout and the size of the others");
      if (Vk::GetMovedAspects(image.format, image.layout, VK_IMAGE_ASPECT_DEPTH_BIT) != aspects)
         return std::unexpected("the layout of the depth target's stencil isn't known");
      image.range = {aspects, image.range.baseMipLevel, 1, image.range.baseArrayLayer, 1};
      const VkImageView view = get_view(image, nullptr);
      if (view == VK_NULL_HANDLE)
         return std::unexpected("the driver refused the depth target's view");
      key.attachments.depth = image.format;
      key.attachments.writes_depth = depth.write;
      key.depth_compare = depth.compare;
      views.push_back(view);
   }
   key.attachments.clears = pass.clear;
   std::array<Image, MAX_OUTPUTS> outputs = pass.outputs;
   LimitToFirstMip(outputs);
   for (const Image& output : outputs)
   {
      const auto is_same = [&](const Image& other) { return output && SameSubresource(other, output); };
      if (std::ranges::any_of(targets, is_same) || is_same(depth.image))
         return std::unexpected("one of its outputs is also a target");
   }
   std::memcpy(key.blend.data(), &pass.blend, sizeof(pass.blend));
   const Expected<const Pipeline*> pipeline = GetPipeline(dispatch, key, pass.blend);
   if (!pipeline)
      return std::unexpected(pipeline.error());
   Inputs inputs = pass.inputs;
   inputs.linear_first = key.linear_first;
   Expected<Bound> bound = Bind(*recorded, **pipeline, inputs, {.targets = targets, .depth = depth.image ? &depth : nullptr, .outputs = outputs, .buffers = pass.written_buffers}, pass.custom);
   if (!bound)
      return std::unexpected(bound.error());
   const VkFramebufferCreateInfo framebuffer_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = (*pipeline)->render_pass,
      .attachmentCount = uint32_t(views.size()),
      .pAttachments = views.data(),
      .width = size.width,
      .height = size.height,
      .layers = 1};
   const VkFramebuffer framebuffer = recorded->arena->CreateFramebuffer(framebuffer_info);
   if (framebuffer == VK_NULL_HANDLE)
      return std::unexpected("the driver refused the framebuffer");

   Barriers barriers = bound->barriers;
   for (const Image& target : targets)
   {
      barriers.Add(target, target.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      Database::Vulkan::Reference(command_buffer, target.object);
   }
   if (depth.image)
   {
      barriers.Add(depth.image, depth.image.layout, GetDepthLayout(depth.write));
      Database::Vulkan::Reference(command_buffer, depth.image.object);
   }
   Begin(*recorded, **pipeline, *bound, barriers, VK_PIPELINE_BIND_POINT_GRAPHICS);
   const VkRect2D area = {.extent = {pass.viewport_size.x ? std::min(pass.viewport_size.x, size.width) : size.width,
                             pass.viewport_size.y ? std::min(pass.viewport_size.y, size.height) : size.height}};
   std::array<VkClearValue, 3> clears = {}; // In the attachments' order
   if (depth.image)
      clears[targets.size()].depthStencil.depth = 1.f;
   const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = (*pipeline)->render_pass,
      .framebuffer = framebuffer,
      .renderArea = area,
      .clearValueCount = pass.clear ? uint32_t(views.size()) : 0,
      .pClearValues = clears.data()};
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   functions.CmdBeginRenderPass(command_buffer, &begin, VK_SUBPASS_CONTENTS_INLINE);
   // D3D's: y is up in clip space, which own vertex shaders are compiled for (-fvk-invert-y)
   const VkViewport viewport = {.width = float(pass.viewport_size.x ? pass.viewport_size.x : size.width),
      .height = float(pass.viewport_size.y ? pass.viewport_size.y : size.height),
      .maxDepth = 1.f};
   functions.CmdSetViewport(command_buffer, 0, 1, &viewport);
   functions.CmdSetScissor(command_buffer, 0, 1, &area);
   functions.CmdDraw(command_buffer, pass.vertex_count, 1, 0, 0);
   functions.CmdEndRenderPass(command_buffer);
   barriers.GetReversed().Record(dispatch, command_buffer);
#if DEVELOPMENT
   Trace::Vulkan::LumaPass& traced = bound->traced;
   traced.name = name;
   traced.shaders = {{{Database::GetName(pass.vertex_shader), key.first.get()}, {Database::GetName(pass.pixel_shader), key.pixel.get()}}};
   for (uint32_t i = 0; i < targets.size(); i++)
      traced.views.push_back({ViewKind::RenderTarget, 0, i, targets[i]});
   if (depth.image)
      traced.views.push_back({ViewKind::Depth, 0, 0, depth.image});
   traced.depth_stencil = GetDepthStencil(key);
   traced.viewport = viewport;
   traced.scissor = area;
   traced.blend = pass.blend;
   traced.vertex_count = pass.vertex_count;
   RecordTrace(*recorded, traced, pass.inputs.sources);
#endif
   return {};
}

Expected<void> TryDispatch(VkCommandBuffer command_buffer, const ComputePass& pass, [[maybe_unused]] std::string_view name)
{
   const Expected<Recorded> recorded = Find(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE);
   if (!recorded)
      return std::unexpected(recorded.error());
   const DeviceDispatch& dispatch = *recorded->dispatch;
   const Expected<std::array<Shader, 2>> shaders = FindShaders(dispatch, {pass.shader, 0}, pass.expected_generation);
   if (!shaders)
      return std::unexpected(shaders.error());
   const Expected<const Pipeline*> pipeline = GetPipeline(dispatch, {.first = (*shaders)[0], .linear_first = pass.inputs.linear_first, .samplers = GetSamplerSlots(pass.inputs)}, OPAQUE_BLEND);
   if (!pipeline)
      return std::unexpected(pipeline.error());
   std::array<Image, MAX_OUTPUTS> outputs = pass.outputs;
   LimitToFirstMip(outputs);
   Expected<Bound> bound = Bind(*recorded, **pipeline, pass.inputs, {.outputs = outputs, .buffers = pass.written_buffers}, pass.custom);
   if (!bound)
      return std::unexpected(bound.error());
   Begin(*recorded, **pipeline, *bound, bound->barriers, VK_PIPELINE_BIND_POINT_COMPUTE);
   dispatch.functions.CmdDispatch(command_buffer, pass.groups[0], pass.groups[1], pass.groups[2]);
   bound->barriers.GetReversed().Record(dispatch, command_buffer);
#if DEVELOPMENT
   Trace::Vulkan::LumaPass& traced = bound->traced;
   traced.name = name;
   traced.shaders[0] = {Database::GetName(pass.shader), (*shaders)[0].get()};
   traced.compute = true;
   traced.groups = pass.groups;
   RecordTrace(*recorded, traced, pass.inputs.sources);
#endif
   return {};
}

// A set of the game's with other descriptors
struct ReplacedSet
{
   uint32_t index = 0;
   VkDescriptorSet handle = VK_NULL_HANDLE; // Null for one the game pushes, whose `writes` are pushed over it
   std::vector<uint32_t> dynamic_offsets;
   std::vector<VkWriteDescriptorSet> writes;
   // What they point to
   std::vector<VkDescriptorImageInfo> images;
   std::vector<VkDescriptorBufferInfo> buffers;
};

// Whether the call could read it: never written, or its view is gone
bool IsReadable(const DeviceDispatch& dispatch, const Vk::Descriptor& descriptor)
{
   if (descriptor.is_gone)
      return false;
   if (descriptor.image)
      return dispatch.objects->image_views.Find(descriptor.image->handle) == descriptor.image;
   return descriptor.sampler || descriptor.buffer || descriptor.buffer_view;
}

// With the set's mutex held. `last`: what the game has there, null for nothing.
Expected<void> AddWrite(const Recorded& recorded, ReplacedSet& replaced, const Vk::SetLayout::Binding& binding, const BindingOverride& change, const Vk::Descriptor* last)
{
   VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = replaced.handle,
      .dstBinding = change.binding,
      .dstArrayElement = change.element,
      .descriptorCount = 1,
      .descriptorType = binding.type};
   const bool has_image = binding.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || binding.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
   const bool has_sampler = binding.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || binding.type == VK_DESCRIPTOR_TYPE_SAMPLER;
   if (Vk::IsUniform(binding.type) && !change.constants.empty())
   {
      const Resources::Vulkan::Constants memory = recorded.arena->AllocateConstants(change.constants.size());
      if (!memory.data)
         return std::unexpected("there is no memory for its constants");
      std::memcpy(memory.data, change.constants.data(), change.constants.size());
      write.pBufferInfo = &replaced.buffers.emplace_back(memory.buffer, memory.offset, change.constants.size());
   }
   else if (binding.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && change.image)
   {
      if (change.image.layout != VK_IMAGE_LAYOUT_GENERAL || change.image.view == VK_NULL_HANDLE || !(change.image.usage & VK_IMAGE_USAGE_STORAGE_BIT))
         return std::unexpected("shaders can't write an image: it isn't a storage one, or is in another layout");
      write.pImageInfo = &replaced.images.emplace_back(VK_NULL_HANDLE, change.image.view, change.image.layout);
      Database::Vulkan::Reference(recorded.command_buffer->handle, change.image.object);
   }
   else if ((has_image && change.image) || (has_sampler && change.sampler != VK_NULL_HANDLE))
   {
      VkDescriptorImageInfo info = {};
      if (has_image && change.image)
      {
         const VkImageAspectFlags aspects = change.image.range.aspectMask;
         if (!Database::Vulkan::IsReadable(change.image.layout) || change.image.view == VK_NULL_HANDLE || (aspects & (aspects - 1)) != 0)
            return std::unexpected("shaders can't read an image where it is: it has no view of one aspect, or another layout");
         info.imageView = change.image.view;
         info.imageLayout = change.image.layout;
         Database::Vulkan::Reference(recorded.command_buffer->handle, change.image.object);
      }
      else if (has_image)
      {
         if (!last || !last->image || !IsReadable(*recorded.dispatch, *last))
            return std::unexpected("an image of the game's isn't known");
         info.imageView = last->image->handle;
         info.imageLayout = last->layout;
      }
      if (has_sampler && binding.immutable_samplers.empty())
      {
         const Vk::Sampler* sampler = last ? last->GetSampler() : nullptr;
         info.sampler = change.sampler != VK_NULL_HANDLE ? change.sampler : (sampler ? sampler->handle : VK_NULL_HANDLE);
         if (info.sampler == VK_NULL_HANDLE)
            return std::unexpected("a sampler of the game's isn't known");
      }
      else if (change.sampler != VK_NULL_HANDLE)
         return std::unexpected("a sampler is part of the game's layout");
      write.pImageInfo = &replaced.images.emplace_back(info);
   }
   else
      return std::unexpected("a binding is another kind of descriptor, or has nothing in its place");
   replaced.writes.push_back(write);
   return {};
}

Expected<ReplacedSet> ReplaceSet(const Recorded& recorded, const Vk::BoundSet& bound, uint32_t index, std::span<const BindingOverride> overrides)
{
   const DeviceDispatch& dispatch = *recorded.dispatch;
   const auto is_here = [&](const BindingOverride& change) { return change.set == index; };
   if (!bound.set || !bound.set->layout || (!bound.pushed && bound.set->layout->copy == VK_NULL_HANDLE))
      return std::unexpected("the game's descriptor set can't be copied");
   const Vk::SetLayout& layout = *bound.set->layout;
   ReplacedSet replaced = {.index = index, .dynamic_offsets = bound.dynamic_offsets};
   if (!bound.pushed)
   {
      replaced.handle = recorded.arena->AllocateSet(layout.copy, layout.pool_sizes);
      if (replaced.handle == VK_NULL_HANDLE)
         return std::unexpected("there is no memory for its descriptors");
   }
   replaced.images.reserve(overrides.size());
   replaced.buffers.reserve(overrides.size());
   std::vector<VkCopyDescriptorSet> copies;
   std::scoped_lock lock(bound.set->mutex);
   const Vk::DescriptorSet::Bindings& bindings = bound.set->GetBindings(*dispatch.objects);
   for (const BindingOverride& change : overrides | std::views::filter(is_here))
   {
      const auto binding = layout.bindings.find(change.binding);
      if (binding == layout.bindings.end() || change.element >= binding->second.count)
         return std::unexpected("the game's descriptor set hasn't a binding");
      const auto written = bindings.find(change.binding);
      const bool has_last = written != bindings.end() && change.element < written->second.size();
      if (Expected<void> added = AddWrite(recorded, replaced, binding->second, change, has_last ? &written->second[change.element] : nullptr); !added)
         return std::unexpected(std::move(added.error()));
   }
   size_t dynamic = 0; // Of the binding's first one
   for (const auto& [slot, binding] : layout.bindings)
   {
      const auto written = bindings.find(slot);
      for (uint32_t element = 0; element < binding.count; element++)
      {
         const bool is_replaced = std::ranges::any_of(overrides, [&](const BindingOverride& change) { return is_here(change) && change.binding == slot && change.element == element; });
         if (is_replaced && Vk::IsDynamic(binding.type) && dynamic + element < replaced.dynamic_offsets.size())
            replaced.dynamic_offsets[dynamic + element] = 0;
         if (is_replaced || bound.pushed || written == bindings.end() || element >= written->second.size() || !IsReadable(dispatch, written->second[element]))
            continue;
         copies.push_back({.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
            .srcSet = bound.handle,
            .srcBinding = slot,
            .srcArrayElement = element,
            .dstSet = replaced.handle,
            .dstBinding = slot,
            .dstArrayElement = element,
            .descriptorCount = 1});
      }
      dynamic += Vk::IsDynamic(binding.type) ? binding.count : 0;
   }
   if (!bound.pushed)
      dispatch.functions.UpdateDescriptorSets(dispatch.device, uint32_t(replaced.writes.size()), replaced.writes.data(), uint32_t(copies.size()), copies.data());
   return replaced;
}

// Whether the game pushed all of them: only its own pushes tell their layout and stages
bool WerePushed(const Vk::CommandBuffer::State& state, const PushOverride& change)
{
   if (state.pushes.empty())
      return change.offset + change.values.size() <= state.push_constants.size();
   for (size_t i = 0; i < change.values.size(); i++)
   {
      if (std::ranges::none_of(state.pushes, [&](const Vk::ConstantPush& push) { return change.offset + i >= push.offset && change.offset + i < push.offset + push.values.size(); }))
         return false;
   }
   return true;
}

void Push(const Hooks::Vulkan::DeviceFunctions& functions, const Vk::CommandBuffer& command_buffer, const PushOverride& change)
{
   const std::vector<Vk::ConstantPush>& pushes = command_buffer.state.pushes;
   if (pushes.empty())
   {
      const VkPushDataInfoEXT info = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .offset = change.offset, .data = {change.values.data(), change.values.size()}};
      functions.CmdPushDataEXT(command_buffer.handle, &info);
   }
   for (const Vk::ConstantPush& push : pushes)
   {
      const uint32_t first = std::max(change.offset, push.offset);
      const uint32_t end = std::min(change.offset + uint32_t(change.values.size()), push.offset + uint32_t(push.values.size()));
      if (first < end)
         functions.CmdPushConstants(command_buffer.handle, push.layout, push.stages, first, end - first, change.values.data() + (first - change.offset));
   }
}

Expected<void> TryOriginal(const Game::Vulkan::Call& call, std::span<const BindingOverride> overrides, std::span<const PushOverride> pushes)
{
   const VkPipelineBindPoint bind_point = call.dispatch ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   const Expected<Recorded> recorded = Find(call.command_buffer, bind_point);
   if (!recorded)
      return std::unexpected(recorded.error());
   const DeviceDispatch& dispatch = *recorded->dispatch;
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   Vk::CommandBuffer& command_buffer = *recorded->command_buffer;
   const std::vector<Vk::BoundSet>& sets = command_buffer.state.sets[bind_point];
   std::vector<ReplacedSet> replaced;
   for (const BindingOverride& change : overrides)
   {
      if (std::ranges::contains(replaced, change.set, &ReplacedSet::index))
         continue;
      if (change.set >= sets.size())
         return std::unexpected("the game has no descriptor set there");
      Expected<ReplacedSet> set = ReplaceSet(*recorded, sets[change.set], change.set, overrides);
      if (!set)
         return std::unexpected(std::move(set.error()));
      replaced.push_back(std::move(*set));
   }
   if (!std::ranges::all_of(pushes, [&](const PushOverride& change) { return WerePushed(command_buffer.state, change); }))
      return std::unexpected("the game pushed no constants there");

   Vk::Resume(dispatch, command_buffer);
   Vk::RestoreClobbered(dispatch, command_buffer);
   Shaders::Variants::Vulkan::BindLuma(dispatch, command_buffer.handle, call.dispatch != nullptr);
   for (const ReplacedSet& set : replaced)
   {
      const VkPipelineLayout layout = Vk::GetSetLayout(command_buffer.state, bind_point, sets[set.index]);
      if (set.handle == VK_NULL_HANDLE)
         functions.CmdPushDescriptorSet(command_buffer.handle, bind_point, layout, set.index, uint32_t(set.writes.size()), set.writes.data());
      else
         functions.CmdBindDescriptorSets(command_buffer.handle, bind_point, layout, set.index, 1, &set.handle, uint32_t(set.dynamic_offsets.size()), set.dynamic_offsets.data());
   }
   for (const PushOverride& change : pushes)
      Push(functions, command_buffer, change);
   RunOriginal(call);
   command_buffer.state.clobbered[bind_point] = true;
   return {};
}

// Once per pass and reason: a pass that can't run is tried every frame
bool Report(std::string_view name, const Expected<void>& result)
{
   if (result || result.error().empty())
      return result.has_value();
   static std::mutex mutex;
   static std::vector<std::string> reported;
   std::string text = std::format("Vulkan: Luma's pass \"{}\" doesn't run, {}", name, result.error());
   std::scoped_lock lock(mutex);
   if (std::ranges::contains(reported, text))
      return false;
   Log::Error("{}", text);
   reported.push_back(std::move(text));
   return false;
}

std::string_view GetPassName(std::string_view name, uint64_t shader)
{
   return name.empty() ? Database::GetName(shader) : name;
}
} // namespace

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->textures)
      return;
   auto state = std::make_shared<DeviceState>();
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device); instance && instance->get_physical_device_properties)
   {
      VkPhysicalDeviceProperties properties = {};
      instance->get_physical_device_properties(dispatch->physical_device, &properties);
      state->limits = properties.limits;
   }
   dispatch->draw = std::move(state);
}

void StopJobs(const DeviceDispatch& dispatch)
{
   if (!dispatch.draw)
      return;
   std::scoped_lock lock(dispatch.draw->lifetime_mutex);
   dispatch.draw->stopped = true;
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.draw)
      return;
   DeviceState& state = *dispatch.draw;
   std::scoped_lock lock(state.mutex);
   Hooks::Scope::Guard scope;
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   for (const auto& [key, pipeline] : state.pipelines)
   {
      functions.DestroyPipeline(dispatch.device, pipeline.handle, nullptr);
      functions.DestroyPipelineLayout(dispatch.device, pipeline.layout, nullptr);
      functions.DestroyDescriptorSetLayout(dispatch.device, pipeline.set_layout, nullptr);
   }
   for (const auto& [targets, render_pass] : state.render_passes)
      functions.DestroyRenderPass(dispatch.device, render_pass, nullptr);
   for (const auto& [info, sampler] : state.all_samplers)
      functions.DestroySampler(dispatch.device, sampler, nullptr);
   state.pipelines.clear();
   state.render_passes.clear();
   state.samplers = {};
   state.all_samplers.clear();
}

bool PreparePipeline(const DeviceDispatch& dispatch, uint64_t shader, bool linear_first)
{
   if (!dispatch.draw)
      return false;
   const Expected<std::array<Shader, 2>> shaders = FindShaders(dispatch, {shader, 0}, std::nullopt);
   if (!shaders)
      return !shaders.error().empty();
   const Key key = {.first = (*shaders)[0], .linear_first = linear_first};
   DeviceState& state = *dispatch.draw;
   {
      std::scoped_lock lock(state.mutex);
      const auto [it, is_new] = state.pipelines.try_emplace(key);
      if (!is_new)
         return !it->second.pending;
      it->second.pending = true;
   }
   System::Jobs::Queue(
      "Creating pipelines",
      [found = std::weak_ptr(Hooks::Vulkan::FindDevice(dispatch.device)), key] {
         if (const std::shared_ptr<DeviceDispatch> alive = found.lock())
            CreateCompute(*alive, key);
      },
      [] { return System::Jobs::Outcome(); });
   return false;
}

uint32_t GetPipelineCount(const DeviceDispatch& dispatch)
{
   if (!dispatch.draw)
      return 0;
   std::scoped_lock lock(dispatch.draw->mutex);
   return uint32_t(dispatch.draw->pipelines.size());
}

bool DrawFullscreen(VkCommandBuffer command_buffer, const FullscreenPass& pass)
{
   if (!Settings::IsEnabled())
      return false;
   Hooks::Scope::Guard scope;
   const std::string_view name = GetPassName(pass.name, pass.pixel_shader);
   return Report(name, TryDraw(command_buffer, pass, name));
}

bool DispatchCompute(VkCommandBuffer command_buffer, const ComputePass& pass)
{
   if (!Settings::IsEnabled())
      return false;
   Hooks::Scope::Guard scope;
   const std::string_view name = GetPassName(pass.name, pass.shader);
   return Report(name, TryDispatch(command_buffer, pass, name));
}

VkSampler GetSampler(VkDevice device, const VkSamplerCreateInfo& info)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->draw)
      return VK_NULL_HANDLE;
   VkSamplerCreateInfo wanted = info;
   wanted.anisotropyEnable = info.anisotropyEnable && dispatch->creation.sampler_anisotropy;
   DeviceState& state = *dispatch->draw;
   VkResult result = VK_ERROR_FEATURE_NOT_PRESENT; // For a chain: what it points to isn't kept to compare
   if (!info.pNext)
   {
      Hooks::Scope::Guard scope;
      std::scoped_lock lock(state.mutex);
      VkSampler sampler = VK_NULL_HANDLE;
      result = FindSampler(*dispatch, state, wanted, sampler);
      if (result == VK_SUCCESS)
         return sampler;
   }
   static std::atomic<bool> logged = false;
   if (!logged.exchange(true))
      Log::Error("Vulkan: a sampler for Luma's passes couldn't be made ({})", info.pNext ? "its info has a chain" : std::to_string(int32_t(result)));
   return VK_NULL_HANDLE;
}

bool ResolveMSAA(VkCommandBuffer command_buffer, const MSAAResolvePass& pass)
{
   if (!Settings::IsEnabled())
      return false;
   constexpr std::string_view NAME = "Luma MSAA Resolve";
   const VkExtent3D source_size = pass.source.GetSize(), target_size = pass.target.GetSize();
   if (!pass.source || !pass.target || pass.source.samples == VK_SAMPLE_COUNT_1_BIT || pass.source.range.layerCount != 1 || pass.target.range.layerCount != 1 ||
      source_size.width != target_size.width || source_size.height != target_size.height)
      return Report(NAME, std::unexpected("the source isn't an image with samples, or the target isn't one of the same size and a single layer"));
   const std::array sources = {pass.source, pass.exposure};
   FullscreenPass draw = {
      .name = NAME, .vertex_shader = "Copy_VS"_h, .pixel_shader = pass.pixel_shader, .inputs = {.sources = sources, .constants = pass.exposure_constants}};
   if (Luma::Utils::Format::Vulkan::GetAspects(pass.target.format) & VK_IMAGE_ASPECT_DEPTH_BIT)
      draw.depth = {.image = pass.target, .write = true};
   else
      draw.target = pass.target;
   return DrawFullscreen(command_buffer, draw);
}

bool DrawOriginal(const Game::Vulkan::Call& call, std::span<const BindingOverride> overrides, std::span<const PushOverride> pushes)
{
   if (!Settings::IsEnabled())
      return false;
   Hooks::Scope::Guard scope;
   const uint32_t hash = call.hashes[size_t(call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel)];
   return Report(std::format("the game's 0x{:08X}", hash), TryOriginal(call, overrides, pushes));
}

VkSampler GetSampler(VkDevice device, VkFilter filter)
{
   return GetSampler(device, GetSamplerInfo(filter == VK_FILTER_LINEAR));
}

bool Copy(VkCommandBuffer command_buffer, const Image& source, const Image& target)
{
   if (!source)
      return Report("Luma Copy", std::unexpected("there is no source"));
   return DrawFullscreen(command_buffer, {.name = "Luma Copy", .vertex_shader = "Copy_VS"_h, .pixel_shader = "Copy_PS"_h, .inputs = {.sources = {&source, 1}}, .target = target});
}

bool Scale(VkCommandBuffer command_buffer, const Image& source, const Image& target)
{
   if (!source)
      return Report("Luma Scale", std::unexpected("there is no source"));
   return DrawFullscreen(command_buffer, {.name = "Luma Scale", .vertex_shader = "Scale_VS"_h, .pixel_shader = "Scale_PS"_h, .inputs = {.sources = {&source, 1}}, .target = target});
}

bool LeaveRenderPass(VkCommandBuffer command_buffer, std::string_view name)
{
   Hooks::Scope::Guard scope;
   const Expected<Recorded> recorded = Find(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE);
   if (!recorded)
      return Report(name, std::unexpected(recorded.error()));
   Vk::Suspend(*recorded->dispatch, *recorded->command_buffer);
   recorded->command_buffer->state.clobbered = {true, true};
   return true;
}

void Transition(VkCommandBuffer command_buffer, Image& image, VkImageLayout layout)
{
   const DeviceDispatch* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch || !image || image.layout == layout)
      return;
   Hooks::Scope::Guard scope;
   Vk::MoveImage(*dispatch, command_buffer, image.image, GetMovedRange(image, image.layout, layout), image.layout, layout);
   Database::Vulkan::Reference(command_buffer, image.object);
   image.layout = layout;
}
} // namespace Vulkan

void RunOriginal(const Game::Vulkan::Call& call)
{
   (*call.original)();
}
} // namespace Draw
} // namespace Luma
