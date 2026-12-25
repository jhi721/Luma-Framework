#include "Display/Vulkan/VulkanComposition.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <iterator>
#include <optional>
#include <utility>

#include <Windows.h>

#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderStore.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#endif
#include "Utils/Vulkan/VulkanMemory.hpp"

namespace Luma {
namespace Display {
namespace Composition {
namespace Vulkan {
namespace {
constexpr uint32_t CBUFFERS = 3; // LumaSettings, LumaData, LumaComposition
// D3D's constant buffer alignment, which is also the most a Vulkan device can ask for
constexpr uint32_t ALIGNMENT = 256;

constexpr uint64_t PRESENT_WAIT_NS = 2'000'000'000;
// Before something the GPU may use is destroyed: a wait that gave up would free it under a slow GPU. A lost device ends it.
constexpr uint64_t DESTROY_WAIT_NS = UINT64_MAX;

// Two shaders take the helper about a second. An error of it ends the wait too.
constexpr ULONGLONG SHADERS_WAIT_MS = 10'000;

constexpr uint32_t Align(uint32_t size)
{
   return (size + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
}

constexpr std::array<uint32_t, CBUFFERS> SIZES = {Resources::LumaCBuffers::SETTINGS_SIZE, Resources::LumaCBuffers::DATA_SIZE, (sizeof(CB::LumaCompositionData) + 15) / 16 * 16};
constexpr std::array<uint32_t, CBUFFERS> OFFSETS = {0, Align(SIZES[0]), Align(SIZES[0]) + Align(SIZES[1])};
constexpr uint32_t FRAME_SIZE = OFFSETS[2] + Align(SIZES[2]);

std::unexpected<std::string> Failed(const char* function, VkResult result)
{
   return std::unexpected(std::format("{} failed ({})", function, int32_t(result)));
}

std::array<uint32_t, CBUFFERS> GetSlots()
{
   return {Resources::LumaCBuffers::GetOptions().settings_slot, Resources::LumaCBuffers::GetOptions().data_slot, Resources::LumaCBuffers::GetCompositionSlot()};
}

Resources::Database::ShaderState GetShader(VkDevice device, uint64_t name_hash)
{
   const std::optional<uint32_t> index = Resources::Database::Find(name_hash);
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device);
   return index && store ? Resources::Database::GetShader(*store, *index) : Resources::Database::ShaderState();
}

// The first start of a 32 bit game compiles while the game runs (Shaders::StartBuild), these two first. Its images can't be passed on unchanged
// instead: their values are only right in SDR.
void WaitForShaders(VkDevice device)
{
   const auto is_pending = [device](uint64_t name_hash) {
      const Resources::Database::ShaderState shader = GetShader(device, name_hash);
      return !shader.compiled && !shader.failed;
   };
   const ULONGLONG start = GetTickCount64();
   while (Shaders::IsCompiling() && (is_pending(VERTEX_SHADER) || is_pending(PIXEL_SHADER)))
   {
      if (GetTickCount64() - start > SHADERS_WAIT_MS)
      {
         Log::Warning("Display: composition's shaders still compile, the image is black until they're ready");
         return;
      }
      Sleep(1);
   }
}
} // namespace

std::expected<std::unique_ptr<Renderer>, std::string> Renderer::Create(const DeviceDispatch& dispatch, const Images& images)
{
   Hooks::Scope::Guard scope;
   std::unique_ptr<Renderer> created(new Renderer());
   if (const std::expected<void, std::string> initialized = created->Initialize(dispatch, images); !initialized)
      return std::unexpected(initialized.error());
   return created;
}

std::expected<void, std::string> Renderer::Initialize(const DeviceDispatch& dispatch, const Images& images)
{
   device = dispatch.device;
   functions = dispatch.functions;
   extent = images.extent;
   target_format = images.target_format;
   target_layout = images.target_layout;

   VkAttachmentDescription attachment = {
      .format = images.target_format,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = images.target_layout,
   };
   const VkAttachmentReference color_attachment = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color_attachment};
   // After the acquire's semaphore, which the game's work waited for
   const VkSubpassDependency dependencies[] = {
      {
         .srcSubpass = VK_SUBPASS_EXTERNAL,
         .dstSubpass = 0,
         .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      },
      {
         .srcSubpass = 0,
         .dstSubpass = VK_SUBPASS_EXTERNAL,
         .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
      },
   };
   const VkRenderPassCreateInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &attachment,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = uint32_t(std::size(dependencies)),
      .pDependencies = dependencies,
   };
   if (const VkResult result = functions.CreateRenderPass(device, &pass_info, nullptr, &render_pass); result != VK_SUCCESS)
      return Failed("vkCreateRenderPass", result);
   // The pipeline is for both: only the layouts can differ
   attachment.finalLayout = Resources::Allocator::Vulkan::REST_LAYOUT;
   if (const VkResult result = functions.CreateRenderPass(device, &pass_info, nullptr, &hudless_pass); result != VK_SUCCESS)
      return Failed("vkCreateRenderPass", result);
   const VkSamplerCreateInfo sampler_info = {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .maxLod = VK_LOD_CLAMP_NONE,
   };
   if (const VkResult result = functions.CreateSampler(device, &sampler_info, nullptr, &sampler); result != VK_SUCCESS)
      return Failed("vkCreateSampler", result);

   // The game's image at t0, debug draw's textures after it, the sampler at s0. Luma's cbuffers are in their own set.
   std::vector<VkDescriptorSetLayoutBinding> view_bindings = {
      {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT},
      {.binding = Shaders::Compiler::OWN_SPIRV_SAMPLER_SHIFT, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .pImmutableSamplers = &sampler},
   };
#if DEVELOPMENT
   for (uint32_t slot = Trace::DebugDraw::Vulkan::FIRST_SLOT; slot < Trace::DebugDraw::Vulkan::FIRST_SLOT + Trace::DebugDraw::Vulkan::SLOT_COUNT; slot++)
      view_bindings.push_back({.binding = slot, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT});
#endif
   const std::array<uint32_t, CBUFFERS> slots = GetSlots();
   VkDescriptorSetLayoutBinding cbuffer_bindings[CBUFFERS] = {};
   for (uint32_t i = 0; i < CBUFFERS; i++)
      cbuffer_bindings[i] = {.binding = slots[i], .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
   const std::pair<std::span<const VkDescriptorSetLayoutBinding>, VkDescriptorSetLayout*> set_layouts[] = {
      {{}, &empty_layout}, {view_bindings, &views_layout}, {cbuffer_bindings, &cbuffers_layout}};
   for (const auto& [bindings, set_layout] : set_layouts)
   {
      const VkDescriptorSetLayoutCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
      if (const VkResult result = functions.CreateDescriptorSetLayout(device, &info, nullptr, set_layout); result != VK_SUCCESS)
         return Failed("vkCreateDescriptorSetLayout", result);
   }
   std::array<VkDescriptorSetLayout, Resources::Bindings::VULKAN_SET + 1> layouts;
   layouts.fill(empty_layout);
   layouts.front() = views_layout;
   layouts.back() = cbuffers_layout;
   const VkPipelineLayoutCreateInfo layout_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = uint32_t(layouts.size()), .pSetLayouts = layouts.data()};
   if (const VkResult result = functions.CreatePipelineLayout(device, &layout_info, nullptr, &layout); result != VK_SUCCESS)
      return Failed("vkCreatePipelineLayout", result);

   const uint32_t count = uint32_t(images.targets.size() * 2); // Each with a hudless one
   if (const std::expected<void, std::string> created = CreateBuffer(dispatch, count); !created)
      return created;
   const VkDescriptorPoolSize pool_sizes[] = {
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, count * uint32_t(view_bindings.size() - 1)}, {VK_DESCRIPTOR_TYPE_SAMPLER, count}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, count * CBUFFERS}};
   const VkDescriptorPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = count * 2, .poolSizeCount = uint32_t(std::size(pool_sizes)), .pPoolSizes = pool_sizes};
   if (const VkResult result = functions.CreateDescriptorPool(device, &pool_info, nullptr, &descriptor_pool); result != VK_SUCCESS)
      return Failed("vkCreateDescriptorPool", result);
   frames.resize(images.targets.size());
   for (uint32_t i = 0; i < frames.size(); i++)
   {
      if (const std::expected<void, std::string> created = CreateFrame(frames[i], i, images); !created)
         return created;
   }
   return {};
}

std::expected<void, std::string> Renderer::CreateBuffer(const DeviceDispatch& dispatch, uint32_t count)
{
   const VkBufferCreateInfo buffer_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = VkDeviceSize(FRAME_SIZE) * count, .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
   if (const VkResult result = functions.CreateBuffer(device, &buffer_info, nullptr, &buffer); result != VK_SUCCESS)
      return Failed("vkCreateBuffer", result);
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (!instance || !instance->get_physical_device_memory_properties)
      return std::unexpected("the device's instance is unknown");
   VkPhysicalDeviceMemoryProperties properties = {};
   instance->get_physical_device_memory_properties(dispatch.physical_device, &properties);
   VkMemoryRequirements requirements = {};
   functions.GetBufferMemoryRequirements(device, buffer, &requirements);
   constexpr VkMemoryPropertyFlags MAPPED = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   const auto allocate = [&](uint32_t type) {
      const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
      return functions.AllocateMemory(device, &info, nullptr, &memory);
   };
   if (const VkResult result =
          Utils::Vulkan::AllocateMemory(properties, requirements.size, requirements.memoryTypeBits, {MAPPED | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, MAPPED}, allocate);
      result != VK_SUCCESS)
      return Failed("vkAllocateMemory", result);
   if (const VkResult result = functions.BindBufferMemory(device, buffer, memory, 0); result != VK_SUCCESS)
      return Failed("vkBindBufferMemory", result);
   void* address = nullptr;
   if (const VkResult result = functions.MapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &address); result != VK_SUCCESS)
      return Failed("vkMapMemory", result);
   mapped = static_cast<std::byte*>(address);
   return {};
}

std::expected<void, std::string> Renderer::CreateFrame(Frame& frame, uint32_t index, const Images& images)
{
   frame.source = images.sources[index];
   frame.target = images.targets[index];
   const VkImageViewUsageCreateInfo source_usage = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
   const VkImageViewCreateInfo source_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = images.extended_usage ? &source_usage : nullptr,
      .image = frame.source,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = images.source_format,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   VkImageViewCreateInfo target_info = source_info;
   target_info.pNext = nullptr;
   target_info.image = frame.target;
   target_info.format = images.target_format;
   VkResult result = functions.CreateImageView(device, &source_info, nullptr, &frame.source_view);
   if (result == VK_SUCCESS)
      result = functions.CreateImageView(device, &target_info, nullptr, &frame.target_view);
   if (result != VK_SUCCESS)
      return Failed("vkCreateImageView", result);
   result = CreateFramebuffer(render_pass, frame.target_view, frame.shown.framebuffer);
   if (result != VK_SUCCESS)
      return Failed("vkCreateFramebuffer", result);
   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
   const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   result = functions.CreateFence(device, &fence_info, nullptr, &frame.fence);
   if (result != VK_SUCCESS)
      return Failed("vkCreateFence", result);
   result = functions.CreateSemaphore(device, &semaphore_info, nullptr, &frame.composed);
   if (result != VK_SUCCESS)
      return Failed("vkCreateSemaphore", result);
   if (const std::expected<void, std::string> created = CreateOutput(frame.shown, index * 2); !created)
      return created;
   WriteView(frame.shown, frame.source_view);
   return CreateOutput(frame.hudless, index * 2 + 1);
}

std::expected<void, std::string> Renderer::CreateOutput(Output& output, uint32_t index)
{
   const VkDescriptorSetLayout set_layouts[] = {views_layout, cbuffers_layout};
   const VkDescriptorSetAllocateInfo sets_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = descriptor_pool, .descriptorSetCount = 2, .pSetLayouts = set_layouts};
   VkDescriptorSet sets[2] = {};
   if (const VkResult result = functions.AllocateDescriptorSets(device, &sets_info, sets); result != VK_SUCCESS)
      return Failed("vkAllocateDescriptorSets", result);
   output.views = sets[0];
   output.cbuffers = sets[1];
   output.contents = mapped + size_t(FRAME_SIZE) * index;
   const std::array<uint32_t, CBUFFERS> slots = GetSlots();
   VkDescriptorBufferInfo buffers[CBUFFERS] = {};
   VkWriteDescriptorSet writes[CBUFFERS] = {};
   for (uint32_t i = 0; i < CBUFFERS; i++)
   {
      buffers[i] = {buffer, VkDeviceSize(FRAME_SIZE) * index + OFFSETS[i], SIZES[i]};
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = output.cbuffers,
         .dstBinding = slots[i],
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .pBufferInfo = &buffers[i]};
   }
   functions.UpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);
   return {};
}

VkResult Renderer::CreateFramebuffer(VkRenderPass pass, VkImageView target, VkFramebuffer& framebuffer) const
{
   const VkFramebufferCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = 1,
      .pAttachments = &target,
      .width = extent.width,
      .height = extent.height,
      .layers = 1,
   };
   return functions.CreateFramebuffer(device, &info, nullptr, &framebuffer);
}

bool Renderer::UpdateHudlessTarget(const DeviceDispatch& dispatch, Frame& frame, VkQueue queue) const
{
   const std::optional<Resources::Database::Vulkan::Texture> texture =
      Resources::Database::GetTexture(device, Resources::Database::Fg::COMPOSED_HUDLESS, extent.width, extent.height, target_format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   if (!texture || texture->view == VK_NULL_HANDLE)
      return false;
   if (texture->created)
      Resources::Database::Vulkan::OnSubmit(dispatch, queue, *texture); // Its first contents, which would come over these
   if (frame.hudless_target.image == texture->image)
      return true;
   functions.DestroyFramebuffer(device, std::exchange(frame.hudless.framebuffer, VkFramebuffer(VK_NULL_HANDLE)), nullptr);
   frame.hudless_target = {};
   if (CreateFramebuffer(hudless_pass, texture->view, frame.hudless.framebuffer) != VK_SUCCESS)
      return false;
   frame.hudless_target = *texture;
   return true;
}

void Renderer::WriteView(const Output& output, VkImageView source) const
{
   const VkDescriptorImageInfo view = {.imageView = source, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = output.views,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
      .pImageInfo = &view};
   functions.UpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

Renderer::~Renderer()
{
   Hooks::Scope::Guard scope;
   for (Frame& frame : frames)
   {
      Wait(frame, DESTROY_WAIT_NS);
      functions.DestroyCommandPool(device, frame.command_pool, nullptr);
      functions.DestroySemaphore(device, frame.composed, nullptr);
      functions.DestroyFence(device, frame.fence, nullptr);
      functions.DestroyFramebuffer(device, frame.shown.framebuffer, nullptr);
      functions.DestroyFramebuffer(device, frame.hudless.framebuffer, nullptr);
      functions.DestroyImageView(device, frame.target_view, nullptr);
      functions.DestroyImageView(device, frame.source_view, nullptr);
   }
   functions.DestroyPipeline(device, pipeline, nullptr);
   functions.DestroyDescriptorPool(device, descriptor_pool, nullptr);
   functions.DestroyBuffer(device, buffer, nullptr);
   functions.FreeMemory(device, memory, nullptr);
   functions.DestroyPipelineLayout(device, layout, nullptr);
   for (const VkDescriptorSetLayout set_layout : {empty_layout, views_layout, cbuffers_layout})
      functions.DestroyDescriptorSetLayout(device, set_layout, nullptr);
   functions.DestroySampler(device, sampler, nullptr);
   functions.DestroyRenderPass(device, hudless_pass, nullptr);
   functions.DestroyRenderPass(device, render_pass, nullptr);
}

bool Renderer::Wait(Frame& frame, uint64_t timeout_ns) const
{
   if (frame.in_flight && Hooks::Vulkan::IsOver(functions, device, frame.fence, timeout_ns))
      frame.in_flight = false;
   return !frame.in_flight;
}

bool Renderer::WaitForWork(uint64_t timeout_ns)
{
   return std::ranges::all_of(frames, [&](Frame& frame) { return Wait(frame, timeout_ns); });
}

void Renderer::UpdatePipeline()
{
   if (!std::exchange(waited, true))
      WaitForShaders(device);
   std::shared_ptr<const Shaders::CompiledShader> vertex = GetShader(device, VERTEX_SHADER).compiled;
   std::shared_ptr<const Shaders::CompiledShader> pixel = GetShader(device, PIXEL_SHADER).compiled;
   if (!vertex || !pixel || (vertex == vertex_shader && pixel == pixel_shader))
      return;
   // Only after a reload: the frames in flight use the old one. At the next present when they take long.
   if (pipeline != VK_NULL_HANDLE && !WaitForWork(PRESENT_WAIT_NS))
      return;
   vertex_shader = std::move(vertex);
   pixel_shader = std::move(pixel);

   VkPipelineShaderStageCreateInfo stages[2] = {};
   VkResult result = VK_SUCCESS;
   for (uint32_t i = 0; i < std::size(stages) && result == VK_SUCCESS; i++)
   {
      const Shaders::CompiledShader& shader = i == 0 ? *vertex_shader : *pixel_shader;
      const VkShaderModuleCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = shader.bytecode.size(), .pCode = reinterpret_cast<const uint32_t*>(shader.bytecode.data())};
      stages[i] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT, .pName = "main"};
      result = functions.CreateShaderModule(device, &info, nullptr, &stages[i].module);
   }
   const VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   const VkPipelineInputAssemblyStateCreateInfo assembly = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
   const VkViewport viewport = {0.f, 0.f, float(extent.width), float(extent.height), 0.f, 1.f};
   const VkRect2D scissor = {{0, 0}, extent};
   const VkPipelineViewportStateCreateInfo viewports = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
   const VkPipelineRasterizationStateCreateInfo rasterization = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.f};
   const VkPipelineMultisampleStateCreateInfo multisample = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineColorBlendAttachmentState attachment = {
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
   const VkPipelineColorBlendStateCreateInfo blend = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment};
   const VkGraphicsPipelineCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = uint32_t(std::size(stages)),
      .pStages = stages,
      .pVertexInputState = &vertex_input,
      .pInputAssemblyState = &assembly,
      .pViewportState = &viewports,
      .pRasterizationState = &rasterization,
      .pMultisampleState = &multisample,
      .pColorBlendState = &blend,
      .layout = layout,
      .renderPass = render_pass,
   };
   VkPipeline created = VK_NULL_HANDLE;
   if (result == VK_SUCCESS)
      result = functions.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
   for (const VkPipelineShaderStageCreateInfo& stage : stages)
      functions.DestroyShaderModule(device, stage.module, nullptr);
   if (result != VK_SUCCESS)
   {
      Log::Error("Display: composition's Vulkan pipeline couldn't be created ({})", int32_t(result));
      return;
   }
   functions.DestroyPipeline(device, pipeline, nullptr);
   pipeline = created;
}

bool Renderer::Draw([[maybe_unused]] const DeviceDispatch& dispatch, [[maybe_unused]] VkQueue queue, VkCommandBuffer command_buffer, VkRenderPass target_pass, Output& output, const Pass& pass) const
{
   Resources::Database::CustomData custom = pass.custom;
#if DEVELOPMENT
   if (!Trace::DebugDraw::Vulkan::Bind(dispatch, queue, command_buffer, output.views, output.debug_draw, custom.custom_data_2, custom.custom_data_3))
      return false;
#endif
   const Resources::Database::WriteTarget target = {.device = Device(device), .device_data = Devices::Find(device)};
   Resources::LumaCBuffers::WriteSettings({output.contents + OFFSETS[0], SIZES[0]}, custom, target);
   Resources::LumaCBuffers::WriteData({output.contents + OFFSETS[1], SIZES[1]}, custom, target);
   std::memcpy(output.contents + OFFSETS[2], &pass.data, sizeof(pass.data));

   const VkClearValue black = {};
   const VkRenderPassBeginInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = target_pass,
      .framebuffer = output.framebuffer,
      .renderArea = {{0, 0}, extent},
      .clearValueCount = 1,
      .pClearValues = &black,
   };
   functions.CmdBeginRenderPass(command_buffer, &pass_info, VK_SUBPASS_CONTENTS_INLINE);
   if (pipeline != VK_NULL_HANDLE)
   {
      functions.CmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      functions.CmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &output.views, 0, nullptr);
      functions.CmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, Resources::Bindings::VULKAN_SET, 1, &output.cbuffers, 0, nullptr);
      functions.CmdDraw(command_buffer, 4, 1, 0, 0);
   }
   functions.CmdEndRenderPass(command_buffer);
   return true;
}

bool Renderer::Begin(const DeviceDispatch& dispatch, VkQueue queue, Frame& frame)
{
   if (!Wait(frame, PRESENT_WAIT_NS))
      return false;
   const uint32_t family = Hooks::Vulkan::FindQueueFamily(queue);
   if (family != queue_family)
   {
      if (!WaitForWork(PRESENT_WAIT_NS))
         return false;
      for (Frame& other : frames)
      {
         functions.DestroyCommandPool(device, other.command_pool, nullptr);
         other.command_pool = VK_NULL_HANDLE;
      }
      queue_family = family;
   }
   if (frame.command_pool == VK_NULL_HANDLE && Hooks::Vulkan::CreateCommandBuffer(dispatch, queue_family, frame.command_pool, frame.command_buffer) != VK_SUCCESS)
      return false;
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   return functions.BeginCommandBuffer(frame.command_buffer, &begin) == VK_SUCCESS;
}

VkSemaphore Renderer::Submit(const DeviceDispatch& dispatch, VkQueue queue, Frame& frame, std::span<const VkSemaphore> wait_semaphores)
{
   if (functions.EndCommandBuffer(frame.command_buffer) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   functions.ResetFences(device, 1, &frame.fence);
   if (const VkResult result =
          Hooks::Vulkan::Submit(dispatch, queue, frame.command_buffer, wait_semaphores, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, frame.composed, frame.fence);
      result != VK_SUCCESS)
   {
      Log::Warning("Display: composition's vkQueueSubmit failed ({})", int32_t(result));
      return VK_NULL_HANDLE;
   }
   frame.in_flight = true;
   frame.has_layout = true;
   return frame.composed;
}

VkSemaphore Renderer::Compose(const DeviceDispatch& dispatch, VkQueue queue, uint32_t image_index, const Pass& pass, std::span<const VkSemaphore> wait_semaphores, Hudless& hudless)
{
   if (image_index >= frames.size())
      return VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   UpdatePipeline();
   Frame& frame = frames[image_index];
   if (!Begin(dispatch, queue, frame))
      return VK_NULL_HANDLE;
   const VkCommandBuffer command_buffer = frame.command_buffer;
   VkImageMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
      .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = frame.source,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   if (!Draw(dispatch, queue, command_buffer, render_pass, frame.shown, pass))
   {
      functions.EndCommandBuffer(command_buffer); // It can't be begun again while it's recorded
      return VK_NULL_HANDLE;
   }
   // Without shaders both would be black
   if (hudless.source && pipeline != VK_NULL_HANDLE && UpdateHudlessTarget(dispatch, frame, queue))
   {
      frame.hudless_source = hudless.source;
      WriteView(frame.hudless, hudless.source.view);
      if (Draw(dispatch, queue, command_buffer, hudless_pass, frame.hudless, pass))
         hudless.composed = frame.hudless_target;
   }
   std::swap(barrier.oldLayout, barrier.newLayout);
   barrier.srcAccessMask = 0;
   barrier.dstAccessMask = 0;
   functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   return Submit(dispatch, queue, frame, wait_semaphores);
}

VkSemaphore Renderer::Prepare(const DeviceDispatch& dispatch, VkQueue queue, uint32_t image_index, std::span<const VkSemaphore> wait_semaphores)
{
   if (image_index >= frames.size() || frames[image_index].has_layout)
      return VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   Frame& frame = frames[image_index];
   if (!Begin(dispatch, queue, frame))
      return VK_NULL_HANDLE;
   const VkImageMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = target_layout,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = frame.target,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   functions.CmdPipelineBarrier(frame.command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   return Submit(dispatch, queue, frame, wait_semaphores);
}
} // namespace Vulkan
} // namespace Composition
} // namespace Display
} // namespace Luma
