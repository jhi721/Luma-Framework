// A presenting Vulkan app whose every pass is one of the harder cases of Luma's development tools: multisampled targets, several subpasses, secondary
// command buffers, queries, buffers, shader objects, generated commands, ray tracing, two swapchains in a present. ToolsCheck.py reads them.
// The tools mode is a Vulkan 1.3 app, the classic one a 1.0 app with the render passes only.
// Usage: VulkanToolsTest.exe nvidia|amd tools|classic <Luma's vulkan-1.dll or -> [validate] [mistake]. Runs until its stdin closes. Exit code: 0 without
// errors. "queues" presents on the compute queue, the first window's images handed over to it and the second's shared by both families, while
// a thread submits to the graphics queue under the app's own lock and waits for it. "mistake" does one thing per frame that the validation layer reports, "validate" fails on those.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

#include "VulkanApp.hpp"

namespace {
constexpr uint32_t EXTENT = 64, WINDOWS = 2, BUFFER_VALUES = 64;
constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT;
constexpr VkFormat STENCIL_FORMAT = VK_FORMAT_D32_SFLOAT_S8_UINT;
constexpr VkRect2D AREA = {{0, 0}, {EXTENT, EXTENT}};
constexpr VkShaderStageFlags ALL_STAGES = VK_SHADER_STAGE_ALL;

bool picks_pipelines = false; // Whether generated commands can pick a compute pipeline from a set: not with AMD's driver

// clang-format off
#define VK_TOOLS_FUNCTIONS(X) \
   X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkGetBufferDeviceAddress) X(vkCreateShadersEXT) X(vkCmdBindShadersEXT) X(vkCmdSetViewportWithCount) \
   X(vkCmdSetScissorWithCount) X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetVertexInputEXT) X(vkCmdSetPrimitiveTopology) \
   X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetPolygonModeEXT) X(vkCmdSetRasterizationSamplesEXT) X(vkCmdSetSampleMaskEXT) \
   X(vkCmdSetAlphaToCoverageEnableEXT) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) \
   X(vkCmdSetDepthBiasEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetColorBlendEnableEXT) X(vkCmdSetColorWriteMaskEXT) \
   X(vkCreateIndirectCommandsLayoutEXT) X(vkGetGeneratedCommandsMemoryRequirementsEXT) X(vkCmdExecuteGeneratedCommandsEXT) \
   X(vkCreateIndirectExecutionSetEXT) X(vkDestroyIndirectExecutionSetEXT) X(vkDestroyIndirectCommandsLayoutEXT) X(vkDestroyShaderEXT) \
   X(vkCreateRayTracingPipelinesKHR) X(vkGetRayTracingShaderGroupHandlesKHR) X(vkCmdTraceRaysKHR) X(vkCmdSetColorBlendEquationEXT) X(vkCmdPushDescriptorSetKHR) \
   X(vkCmdResolveImage2) X(vkCmdUpdateBuffer) X(vkCmdCopyBuffer) X(vkFlushMappedMemoryRanges) X(vkInvalidateMappedMemoryRanges) X(vkUnmapMemory)
// clang-format on
VK_TOOLS_FUNCTIONS(DECLARE)

bool tools = false;
VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
VkShaderModule vertex_shader = VK_NULL_HANDLE;

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
};

// Without the transfer source usage: reading these back needs Luma to add it. `families`: the ones that share it.
Image CreateImage(VkFormat format, VkImageUsageFlags usage, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, std::span<const uint32_t> families = {})
{
   VkImageCreateInfo info = GetImageInfo(EXTENT, EXTENT, format, usage);
   info.samples = samples;
   info.sharingMode = families.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
   info.queueFamilyIndexCount = uint32_t(families.size());
   info.pQueueFamilyIndices = families.data();
   Image image = {.image = CreateBoundImage(info),
      .aspects = format == DEPTH_FORMAT ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
         : format == STENCIL_FORMAT     ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                                        : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT)};
   image.view = CreateView(image.image, format, image.aspects);
   return image;
}

Image CreateTarget(VkImageUsageFlags usage = 0)
{
   return CreateImage(COLOR_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | usage);
}

// `mapped`: for the CPU, else the GPU's own
Buffer CreateToolsBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool mapped)
{
   VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   const VkBufferUsageFlags2CreateInfoKHR usage2 = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR, .usage = VK_BUFFER_USAGE_2_PREPROCESS_BUFFER_BIT_EXT | VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT_KHR};
   if (!usage)
      info.pNext = &usage2; // The generated commands' own buffer, whose usage has no bit in the first flags
   const bool address = !usage || (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
   Buffer buffer = {.buffer = CREATE(Buffer, info)};
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer.buffer, &requirements);
   constexpr VkMemoryAllocateFlagsInfo ADDRESS_INFO = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   const VkDeviceMemory memory = Allocate(requirements, mapped ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      address ? &ADDRESS_INFO : nullptr);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindBufferMemory(device, buffer.buffer, memory, 0), "vkBindBufferMemory");
   if (void* data = nullptr; mapped)
   {
      Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory");
      buffer.data = static_cast<std::byte*>(data);
   }
   if (address)
   {
      const VkBufferDeviceAddressInfo address_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer.buffer};
      buffer.address = vkGetBufferDeviceAddress(device, &address_info);
   }
   return buffer;
}

// What a pass reads, the rest of the set isn't written
struct Bindings
{
   VkBuffer constants = VK_NULL_HANDLE;
   VkImageView sampled = VK_NULL_HANDLE;
   VkImageView storage = VK_NULL_HANDLE;
   VkBuffer buffer_input = VK_NULL_HANDLE;
   VkBuffer buffer_output = VK_NULL_HANDLE;
   VkBufferView texels = VK_NULL_HANDLE;
   VkBufferView texel_output = VK_NULL_HANDLE;
   VkImageView input_attachment = VK_NULL_HANDLE;
};

VkDescriptorSet CreateSet(const Bindings& bindings)
{
   const VkDescriptorSet set = AllocateSet(descriptor_pool, set_layout);
   const auto write = [set](uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo* image, const VkDescriptorBufferInfo* buffer, const VkBufferView* view) {
      const VkWriteDescriptorSet entry = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, binding, 0, 1, type, image, buffer, view};
      vkUpdateDescriptorSets(device, 1, &entry, 0, nullptr);
   };
   const auto write_image = [&](uint32_t binding, VkDescriptorType type, VkImageView view, VkImageLayout layout) {
      const VkDescriptorImageInfo image = {VK_NULL_HANDLE, view, layout};
      if (view)
         write(binding, type, &image, nullptr, nullptr);
   };
   const auto write_buffer = [&](uint32_t binding, VkDescriptorType type, VkBuffer buffer) {
      const VkDescriptorBufferInfo range = {buffer, 0, VK_WHOLE_SIZE};
      if (buffer)
         write(binding, type, nullptr, &range, nullptr);
   };
   write_buffer(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bindings.constants);
   write_image(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, bindings.sampled, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   write_image(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, bindings.storage, VK_IMAGE_LAYOUT_GENERAL);
   write_buffer(3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bindings.buffer_input);
   write_buffer(4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bindings.buffer_output);
   if (bindings.texels)
      write(5, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, nullptr, nullptr, &bindings.texels);
   if (bindings.texel_output)
      write(6, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, nullptr, nullptr, &bindings.texel_output);
   write_image(7, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, bindings.input_attachment, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   return set;
}

struct Attachment
{
   VkFormat format = COLOR_FORMAT;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   VkImageLayout final_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   // Not stored: reading it back needs Luma to store it
   VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE;
};

struct Subpass
{
   VkAttachmentReference color = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
   VkAttachmentReference depth = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
   VkAttachmentReference input = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
   VkAttachmentReference resolve = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
};

struct Pass
{
   VkRenderPass render_pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
};

VkRenderPass CreateRenderPass(std::span<const Attachment> attachments, std::span<const Subpass> subpasses, const void* chain = nullptr)
{
   std::vector<VkAttachmentDescription> descriptions;
   for (const Attachment& attachment : attachments)
      descriptions.push_back({.format = attachment.format,
         .samples = attachment.samples,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = attachment.store,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = attachment.final_layout});
   std::vector<VkSubpassDescription> descriptions2;
   std::vector<VkSubpassDependency> dependencies;
   constexpr VkPipelineStageFlags STAGES = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
   constexpr VkAccessFlags WRITES = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   constexpr VkAccessFlags READS = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
   for (const Subpass& subpass : subpasses)
   {
      const uint32_t index = uint32_t(descriptions2.size());
      dependencies.push_back({index == 0 ? VK_SUBPASS_EXTERNAL : index - 1, index, index == 0 ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : STAGES, STAGES,
         index == 0 ? VK_ACCESS_MEMORY_WRITE_BIT : WRITES, WRITES | READS, 0});
      descriptions2.push_back({.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .inputAttachmentCount = subpass.input.attachment != VK_ATTACHMENT_UNUSED ? 1u : 0u,
         .pInputAttachments = &subpass.input,
         .colorAttachmentCount = 1,
         .pColorAttachments = &subpass.color,
         .pResolveAttachments = subpass.resolve.attachment != VK_ATTACHMENT_UNUSED ? &subpass.resolve : nullptr,
         .pDepthStencilAttachment = subpass.depth.attachment != VK_ATTACHMENT_UNUSED ? &subpass.depth : nullptr});
   }
   dependencies.push_back({uint32_t(subpasses.size() - 1), VK_SUBPASS_EXTERNAL, STAGES, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, WRITES,
      VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0});
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .pNext = chain,
      .attachmentCount = uint32_t(descriptions.size()),
      .pAttachments = descriptions.data(),
      .subpassCount = uint32_t(descriptions2.size()),
      .pSubpasses = descriptions2.data(),
      .dependencyCount = uint32_t(dependencies.size()),
      .pDependencies = dependencies.data()};
   return CREATE(RenderPass, info);
}

struct PipelineState
{
   const char* pixel = nullptr;
   VkRenderPass render_pass = VK_NULL_HANDLE; // Dynamic rendering without one
   uint32_t subpass = 0;
   VkFormat format = COLOR_FORMAT;
   VkFormat depth_format = VK_FORMAT_UNDEFINED;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool additive = false;
   bool line_width = false; // Dynamic
   VkPipelineLayout layout = VK_NULL_HANDLE; // The common one without it
   const void* chain = nullptr; // For dynamic rendering
};

VkPipeline CreatePipeline(const PipelineState& state)
{
   GraphicsPipelineState pipeline(state.layout ? state.layout : pipeline_layout, state.render_pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex_shader, "FullscreenVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader(state.pixel), state.pixel));
   pipeline.info.subpass = state.subpass;
   const VkViewport viewport = {0.f, 0.f, float(EXTENT), float(EXTENT), 0.f, 1.f};
   pipeline.viewports.pViewports = &viewport;
   pipeline.viewports.pScissors = &AREA;
   pipeline.multisample.rasterizationSamples = state.samples;
   const VkStencilOpState stencil = {.passOp = VK_STENCIL_OP_REPLACE, .compareOp = VK_COMPARE_OP_ALWAYS, .compareMask = 0xFF, .writeMask = 0xFF, .reference = 5};
   pipeline.depth_stencil = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = state.depth_format != VK_FORMAT_UNDEFINED,
      .depthWriteEnable = state.depth_format != VK_FORMAT_UNDEFINED,
      .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL,
      .stencilTestEnable = state.depth_format == STENCIL_FORMAT,
      .front = stencil,
      .back = stencil};
   pipeline.targets[0] = {.blendEnable = state.additive,
      .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .colorWriteMask = 0xF};
   constexpr VkDynamicState LINE_WIDTH = VK_DYNAMIC_STATE_LINE_WIDTH;
   pipeline.dynamic.dynamicStateCount = state.line_width ? 1 : 0;
   pipeline.dynamic.pDynamicStates = &LINE_WIDTH;
   const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .pNext = state.chain,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &state.format,
      .depthAttachmentFormat = state.depth_format,
      .stencilAttachmentFormat = state.depth_format == STENCIL_FORMAT ? STENCIL_FORMAT : VK_FORMAT_UNDEFINED};
   if (!state.render_pass)
      pipeline.info.pNext = &rendering;
   return pipeline.Create();
}

VkPipeline CreateComputePipeline(const char* name, const void* chain = nullptr)
{
   return ::CreateComputePipeline(pipeline_layout, LoadShader(name), name, chain);
}

void Transition(VkCommandBuffer commands, const Image& image, VkImageLayout from, VkImageLayout to)
{
   ::Transition(commands, image.image, from, to, image.aspects);
}

void BeginPass(VkCommandBuffer commands, const Pass& pass, uint32_t clears)
{
   VkClearValue values[4] = {};
   values[1].depthStencil = {1.f, 0}; // The second attachment is a depth or a color cleared to 1
   const VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass.render_pass,
      .framebuffer = pass.framebuffer,
      .renderArea = AREA,
      .clearValueCount = clears,
      .pClearValues = values};
   vkCmdBeginRenderPass(commands, &info, VK_SUBPASS_CONTENTS_INLINE);
}

void BeginRendering(VkCommandBuffer commands, const Image& color, const Image* depth = nullptr, VkRenderingFlags flags = 0)
{
   if (!(flags & VK_RENDERING_RESUMING_BIT))
   {
      Transition(commands, color, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      if (depth)
         Transition(commands, *depth, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
   }
   const VkRenderingAttachmentInfo color_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = color.view,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   const VkRenderingAttachmentInfo depth_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = depth ? depth->view : VK_NULL_HANDLE,
      .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue = {.depthStencil = {1.f, 0}}};
   const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .flags = flags,
      .renderArea = AREA,
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color_attachment,
      .pDepthAttachment = depth ? &depth_attachment : nullptr,
      .pStencilAttachment = depth && (depth->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? &depth_attachment : nullptr};
   vkCmdBeginRendering(commands, &info);
}

void Draw(VkCommandBuffer commands, VkPipeline pipeline)
{
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
   vkCmdDraw(commands, 3, 1, 0, 0);
}

void Bind(VkCommandBuffer commands, VkPipelineBindPoint point, VkDescriptorSet set)
{
   vkCmdBindDescriptorSets(commands, point, pipeline_layout, 0, 1, &set, 0, nullptr);
}

// A storage image a dispatch writes, in the layout of its set
Image CreateOutput()
{
   return CreateImage(COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT);
}

// The passes of the 1.0 app too: multisampled targets and several subpasses
class ClassicPasses
{
public:
   ClassicPasses()
   {
      constexpr VkAttachmentReference WRITTEN[] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
      constexpr Attachment COLORS[] = {{}, {}};
      const auto create = [](std::span<const Attachment> attachments, std::span<const Subpass> subpasses, std::initializer_list<VkImageView> views) {
         const VkRenderPass render_pass = CreateRenderPass(attachments, subpasses);
         return Pass{render_pass, CreateFramebuffer(render_pass, EXTENT, EXTENT, std::span(views.begin(), views.size()))};
      };
      constexpr VkSampleCountFlagBits SAMPLES = VK_SAMPLE_COUNT_4_BIT;
      multisampled = CreateImage(COLOR_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, SAMPLES);
      const Image multisampled_depth = CreateImage(DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, SAMPLES);
      const Attachment multisampled_attachments[] = {{.samples = SAMPLES, .final_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {DEPTH_FORMAT, SAMPLES, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ATTACHMENT_STORE_OP_DONT_CARE}};
      const Subpass multisampled_subpass = {.color = WRITTEN[0], .depth = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
      multisampled_pass = create(multisampled_attachments, {&multisampled_subpass, 1}, {multisampled.view, multisampled_depth.view});
      msaa = CreatePipeline({.pixel = "MsaaPS", .render_pass = multisampled_pass.render_pass, .depth_format = DEPTH_FORMAT, .samples = SAMPLES});

      const Image first = CreateTarget(VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
      const Subpass subpasses[] = {{.color = WRITTEN[0]}, {.color = WRITTEN[1], .input = {0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}}};
      subpasses_pass = create(COLORS, subpasses, {first.view, CreateTarget().view});
      subpasses_set = CreateSet({.input_attachment = first.view});
      sub_first = CreatePipeline({.pixel = "SubFirstPS", .render_pass = subpasses_pass.render_pass});
      sub_second = CreatePipeline({.pixel = "SubSecondPS", .render_pass = subpasses_pass.render_pass, .subpass = 1});

      // The second subpass neither uses nor preserves what the first one wrote
      const Subpass losing[] = {{.color = WRITTEN[0]}, {.color = WRITTEN[1]}};
      losing_pass = create(COLORS, losing, {CreateTarget().view, CreateTarget().view});
      lost = CreatePipeline({.pixel = "LostPS", .render_pass = losing_pass.render_pass});

      const Attachment resolving_attachments[] = {{.samples = SAMPLES}, {}};
      const Subpass resolving[] = {{.color = WRITTEN[0], .resolve = WRITTEN[1]}, {.color = WRITTEN[0]}};
      resolving_pass = create(resolving_attachments, resolving, {CreateImage(COLOR_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, SAMPLES).view, CreateTarget().view});
      resolved = CreatePipeline({.pixel = "ResolvedPS", .render_pass = resolving_pass.render_pass, .samples = SAMPLES});
   }

   void Record(VkCommandBuffer commands) const
   {
      BeginPass(commands, multisampled_pass, 2);
      Draw(commands, msaa);
      vkCmdEndRenderPass(commands);

      Bind(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, subpasses_set);
      BeginPass(commands, subpasses_pass, 2);
      Draw(commands, sub_first);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
      Draw(commands, sub_second);
      vkCmdEndRenderPass(commands);

      BeginPass(commands, losing_pass, 2);
      Draw(commands, lost);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdEndRenderPass(commands);

      BeginPass(commands, resolving_pass, 2);
      Draw(commands, resolved);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdEndRenderPass(commands);
   }

   Image multisampled;

private:
   Pass multisampled_pass, subpasses_pass, losing_pass, resolving_pass;
   VkPipeline msaa, sub_first, sub_second, lost, resolved;
   VkDescriptorSet subpasses_set;
};

// Secondary command buffers, queries, buffers and what the passes of a 1.3 app can be
class ToolsPasses
{
public:
   ToolsPasses(const Image& multisampled, VkCommandPool pool)
   {
      // Multiview of no views: a structure chain that changes nothing
      constexpr uint32_t NO_VIEWS = 0;
      const VkRenderPassMultiviewCreateInfo multiview = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO, .subpassCount = 1, .pViewMasks = &NO_VIEWS};
      constexpr Attachment COLOR = {};
      constexpr Subpass EXTENDED = {.color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
      extended_pass.render_pass = CreateRenderPass({&COLOR, 1}, {&EXTENDED, 1}, &multiview);
      const VkImageView extended_view = CreateTarget().view;
      extended_pass.framebuffer = CreateFramebuffer(extended_pass.render_pass, EXTENT, EXTENT, {&extended_view, 1});
      extended = CreatePipeline({.pixel = "ExtendedPS", .render_pass = extended_pass.render_pass});

      constants = CreateBuffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
      const float color[4] = {0.5f, 0.25f, 0.125f, 0.5f};
      memcpy(constants.data, color, sizeof(color));
      secondary_set = CreateSet({.constants = constants.buffer, .sampled = multisampled.view});
      secondary_first = CreatePipeline({.pixel = "SecondaryFirstPS"});
      secondary_last = CreatePipeline({.pixel = "SecondaryLastPS", .additive = true});
      secondary_compute = CreateComputePipeline("SecondaryCS");
      secondary_compute_set = CreateSet({.storage = secondary_output.view});
      secondary_draws = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      secondary_dispatch = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);

      const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 2};
      queries = CREATE(QueryPool, query_info);
      query = CreatePipeline({.pixel = "QueryPS"});
      queried_first = CreatePipeline({.pixel = "QueriedFirstPS"});
      // One that generated commands could pick can't be made again
      constexpr VkPipelineCreateFlags2CreateInfoKHR PICKED = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, .flags = VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT};
      queried_last = CreatePipeline({.pixel = "QueriedLastPS", .additive = true, .chain = picks_pipelines ? &PICKED : nullptr});

      CreateBufferPass();

      suspended = CreatePipeline({.pixel = "SuspendedPS"});
      integer = CreatePipeline({.pixel = "IntegerPS", .format = VK_FORMAT_R32_UINT});
      for (size_t i = 0; i < std::size(SIGNED_FORMATS); i++)
      {
         signed_targets[i] = CreateImage(SIGNED_FORMATS[i], VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
         signed_integers[i] = CreatePipeline({.pixel = "SignedPS", .format = SIGNED_FORMATS[i]});
      }
      integer_msaa = CreatePipeline({.pixel = "IntegerMsaaPS", .format = VK_FORMAT_R8_UINT, .samples = VK_SAMPLE_COUNT_4_BIT});
      stencil = CreatePipeline({.pixel = "StencilPS", .depth_format = STENCIL_FORMAT});
      CreateObjects();
      CreateGenerated(generated, "GeneratedCS", false);
      if (picks_pipelines)
         CreateGenerated(picked, "PickedCS", true);
      CreateRays();
   }

   void Record(VkCommandBuffer commands)
   {
      BeginPass(commands, extended_pass, 1);
      Draw(commands, extended);
      vkCmdEndRenderPass(commands);

      const VkCommandBufferInheritanceRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
         .flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
         .colorAttachmentCount = 1,
         .pColorAttachmentFormats = &COLOR_FORMAT,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      const VkCommandBufferInheritanceInfo draws_inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &rendering};
      Begin(secondary_draws, &draws_inheritance);
      Bind(secondary_draws, VK_PIPELINE_BIND_POINT_GRAPHICS, secondary_set);
      Draw(secondary_draws, secondary_first);
      Draw(secondary_draws, secondary_last);
      End(secondary_draws);
      BeginRendering(commands, secondary_target, nullptr, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
      vkCmdExecuteCommands(commands, 1, &secondary_draws);
      vkCmdEndRendering(commands);
      const VkCommandBufferInheritanceInfo dispatch_inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
      Begin(secondary_dispatch, &dispatch_inheritance, false);
      Transition(secondary_dispatch, secondary_output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      Bind(secondary_dispatch, VK_PIPELINE_BIND_POINT_COMPUTE, secondary_compute_set);
      Dispatch(secondary_dispatch, secondary_compute);
      End(secondary_dispatch);
      vkCmdExecuteCommands(commands, 1, &secondary_dispatch);

      vkCmdResetQueryPool(commands, queries, 0, 2);
      BeginRendering(commands, query_target);
      vkCmdBeginQuery(commands, queries, 0, 0);
      Draw(commands, query);
      vkCmdEndQuery(commands, queries, 0);
      vkCmdEndRendering(commands);
      BeginRendering(commands, queried_target);
      vkCmdBeginQuery(commands, queries, 1, 0);
      Draw(commands, queried_first);
      Draw(commands, queried_last);
      vkCmdEndQuery(commands, queries, 1);
      vkCmdEndRendering(commands);

      Bind(commands, VK_PIPELINE_BIND_POINT_COMPUTE, buffer_set);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, buffer);
      vkCmdDispatch(commands, BUFFER_VALUES / 8, 1, 1);

      BeginRendering(commands, suspended_target, nullptr, VK_RENDERING_SUSPENDING_BIT);
      Draw(commands, suspended);
      vkCmdEndRendering(commands);
      BeginRendering(commands, suspended_target, nullptr, VK_RENDERING_RESUMING_BIT);
      vkCmdEndRendering(commands);

      BeginRendering(commands, integer_target);
      Draw(commands, integer);
      vkCmdEndRendering(commands);
      for (size_t i = 0; i < std::size(SIGNED_FORMATS); i++)
      {
         BeginRendering(commands, signed_targets[i]);
         Draw(commands, signed_integers[i]);
         vkCmdEndRendering(commands);
      }
      BeginRendering(commands, integer_msaa_target);
      Draw(commands, integer_msaa);
      vkCmdEndRendering(commands);
      BeginRendering(commands, stencil_color, &stencil_target);
      Draw(commands, stencil);
      vkCmdEndRendering(commands);

      RecordObjects(commands);

      for (const Generated* dispatch : {&generated, &picked})
      {
         if (!dispatch->pipeline.pipeline)
            continue;
         Transition(commands, dispatch->output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
         Bind(commands, VK_PIPELINE_BIND_POINT_COMPUTE, dispatch->set);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, dispatch->pipeline.pipeline);
         vkCmdExecuteGeneratedCommandsEXT(commands, VK_FALSE, &dispatch->info);
      }

      Transition(commands, rays_output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      Bind(commands, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, rays_set);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, rays);
      const VkStridedDeviceAddressRegionKHR none = {};
      vkCmdTraceRaysKHR(commands, &rays_table, &none, &none, &none, EXTENT, EXTENT, 1);
   }

private:
   static constexpr VkFormat SIGNED_FORMATS[] = {VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R32G32B32A32_SINT};

   struct Generated
   {
      Image output;
      VkDescriptorSet set = VK_NULL_HANDLE;
      VkGeneratedCommandsPipelineInfoEXT pipeline = {};
      VkGeneratedCommandsInfoEXT info = {};
   };

   static void Dispatch(VkCommandBuffer commands, VkPipeline pipeline)
   {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdDispatch(commands, EXTENT / 8, EXTENT / 8, 1);
   }

   void CreateBufferPass()
   {
      constexpr VkDeviceSize BYTES = BUFFER_VALUES * sizeof(float) * 4;
      const Buffer input = CreateBuffer(BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      const Buffer texels = CreateBuffer(BYTES, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT);
      for (uint32_t i = 0; i < BUFFER_VALUES; i++)
      {
         const float value[4] = {float(i), float(i) * 2.f, 3.f, 4.f};
         memcpy(input.data + i * sizeof(value), value, sizeof(value));
         memcpy(texels.data + i * sizeof(value), value, sizeof(value));
      }
      const auto create_view = [](VkBuffer viewed) {
         const VkBufferViewCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = viewed, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .range = VK_WHOLE_SIZE};
         return CREATE(BufferView, info);
      };
      buffer_set = CreateSet({.buffer_input = input.buffer,
         .buffer_output = CreateToolsBuffer(BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false).buffer,
         .texels = create_view(texels.buffer),
         .texel_output = create_view(CreateToolsBuffer(BYTES, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT, false).buffer)});
      buffer = CreateComputePipeline("BufferCS");
   }

   void CreateObjects()
   {
      const VkPushConstantRange range = {ALL_STAGES, 0, 16};
      const std::vector<char> codes[] = {ReadShader("FullscreenVS"), ReadShader("ObjectPS"), ReadShader("ObjectCS")};
      const auto describe = [&](size_t i, VkShaderStageFlagBits stage, VkShaderStageFlags next, const char* name) {
         return VkShaderCreateInfoEXT{.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
            .stage = stage,
            .nextStage = next,
            .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
            .codeSize = codes[i].size(),
            .pCode = codes[i].data(),
            .pName = name,
            .setLayoutCount = 1,
            .pSetLayouts = &set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range};
      };
      const VkShaderCreateInfoEXT infos[] = {describe(0, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, "FullscreenVS"),
         describe(1, VK_SHADER_STAGE_FRAGMENT_BIT, 0, "ObjectPS"), describe(2, VK_SHADER_STAGE_COMPUTE_BIT, 0, "ObjectCS")};
      Check(vkCreateShadersEXT(device, 3, infos, nullptr, objects), "vkCreateShadersEXT");
      for (const VkShaderEXT object : objects)
         cleanup.push_back([object] { vkDestroyShaderEXT(device, object, nullptr); });
      object_set = CreateSet({.storage = object_output.view});
   }

   void RecordObjects(VkCommandBuffer commands)
   {
      BeginRendering(commands, object_target);
      constexpr VkShaderStageFlagBits STAGES[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
      vkCmdBindShadersEXT(commands, 2, STAGES, objects);
      const VkViewport viewport = {0.f, 0.f, float(EXTENT), float(EXTENT), 0.f, 1.f};
      vkCmdSetViewportWithCount(commands, 1, &viewport);
      vkCmdSetScissorWithCount(commands, 1, &AREA);
      vkCmdSetRasterizerDiscardEnable(commands, VK_FALSE);
      vkCmdSetVertexInputEXT(commands, 0, nullptr, 0, nullptr);
      vkCmdSetPrimitiveTopology(commands, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
      vkCmdSetPrimitiveRestartEnable(commands, VK_FALSE);
      vkCmdSetPolygonModeEXT(commands, VK_POLYGON_MODE_FILL);
      vkCmdSetRasterizationSamplesEXT(commands, VK_SAMPLE_COUNT_1_BIT);
      constexpr VkSampleMask MASK = ~0u;
      vkCmdSetSampleMaskEXT(commands, VK_SAMPLE_COUNT_1_BIT, &MASK);
      vkCmdSetAlphaToCoverageEnableEXT(commands, VK_FALSE);
      vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
      vkCmdSetFrontFace(commands, VK_FRONT_FACE_COUNTER_CLOCKWISE);
      vkCmdSetDepthTestEnable(commands, VK_FALSE);
      vkCmdSetDepthWriteEnable(commands, VK_FALSE);
      vkCmdSetDepthBiasEnable(commands, VK_FALSE);
      vkCmdSetStencilTestEnable(commands, VK_FALSE);
      constexpr VkBool32 BLENDS = VK_TRUE;
      vkCmdSetColorBlendEnableEXT(commands, 0, 1, &BLENDS);
      constexpr VkColorBlendEquationEXT ADDITIVE = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD};
      vkCmdSetColorBlendEquationEXT(commands, 0, 1, &ADDITIVE);
      constexpr VkColorComponentFlags WRITTEN = 0xF;
      vkCmdSetColorWriteMaskEXT(commands, 0, 1, &WRITTEN);
      vkCmdDraw(commands, 3, 1, 0, 0);
      vkCmdDraw(commands, 3, 1, 0, 0);
      vkCmdEndRendering(commands);

      Transition(commands, object_output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      Bind(commands, VK_PIPELINE_BIND_POINT_COMPUTE, object_set);
      constexpr VkShaderStageFlagBits COMPUTE = VK_SHADER_STAGE_COMPUTE_BIT;
      vkCmdBindShadersEXT(commands, 1, &COMPUTE, &objects[2]);
      vkCmdDispatch(commands, EXTENT / 8, EXTENT / 8, 1);
   }

   // One dispatch, whose size is in a buffer. `from_set`: after the index of its pipeline in a set of them.
   static void CreateGenerated(Generated& result, const char* name, bool from_set)
   {
      const VkPipelineCreateFlags2CreateInfoKHR flags = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, .flags = VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT};
      const VkPipeline pipeline = CreateComputePipeline(name, from_set ? &flags : nullptr);
      result.output = CreateOutput();
      result.set = CreateSet({.storage = result.output.view});
      VkIndirectExecutionSetEXT pipelines = VK_NULL_HANDLE;
      if (from_set)
      {
         const VkIndirectExecutionSetPipelineInfoEXT set_pipelines = {
            .sType = VK_STRUCTURE_TYPE_INDIRECT_EXECUTION_SET_PIPELINE_INFO_EXT, .initialPipeline = pipeline, .maxPipelineCount = 1};
         const VkIndirectExecutionSetCreateInfoEXT set_info = {
            .sType = VK_STRUCTURE_TYPE_INDIRECT_EXECUTION_SET_CREATE_INFO_EXT, .type = VK_INDIRECT_EXECUTION_SET_INFO_TYPE_PIPELINES_EXT, .info = {.pPipelineInfo = &set_pipelines}};
         pipelines = CREATE(IndirectExecutionSetEXT, set_info);
      }
      const VkIndirectCommandsExecutionSetTokenEXT picks = {.type = VK_INDIRECT_EXECUTION_SET_INFO_TYPE_PIPELINES_EXT, .shaderStages = VK_SHADER_STAGE_COMPUTE_BIT};
      const uint32_t command[] = {0, EXTENT / 8, EXTENT / 8, 1};
      const VkIndirectCommandsLayoutTokenEXT tokens[] = {
         {.sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT, .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_EXECUTION_SET_EXT, .data = {.pExecutionSet = &picks}},
         {.sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT, .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DISPATCH_EXT, .offset = sizeof(uint32_t)}};
      const VkIndirectCommandsLayoutCreateInfoEXT layout_info = {.sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_CREATE_INFO_EXT,
         .shaderStages = VK_SHADER_STAGE_COMPUTE_BIT,
         .indirectStride = sizeof(command),
         .pipelineLayout = pipeline_layout,
         .tokenCount = from_set ? 2u : 1u,
         .pTokens = from_set ? tokens : &tokens[1]};
      const VkIndirectCommandsLayoutEXT layout = CREATE(IndirectCommandsLayoutEXT, layout_info);
      result.pipeline = {.sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT, .pipeline = pipeline};
      void* const chain = from_set ? nullptr : &result.pipeline;
      const VkGeneratedCommandsMemoryRequirementsInfoEXT requirements_info = {
         .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_MEMORY_REQUIREMENTS_INFO_EXT, .pNext = chain, .indirectExecutionSet = pipelines, .indirectCommandsLayout = layout, .maxSequenceCount = 1};
      VkMemoryRequirements2 requirements = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
      vkGetGeneratedCommandsMemoryRequirementsEXT(device, &requirements_info, &requirements);
      const Buffer arguments = CreateToolsBuffer(256, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true);
      memcpy(arguments.data, command, sizeof(command));
      const VkDeviceSize preprocess_size = requirements.memoryRequirements.size;
      const VkDeviceAddress preprocess = preprocess_size ? CreateToolsBuffer(preprocess_size, 0, false).address : 0;
      result.info = {.sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT,
         .pNext = chain,
         .shaderStages = VK_SHADER_STAGE_COMPUTE_BIT,
         .indirectExecutionSet = pipelines,
         .indirectCommandsLayout = layout,
         .indirectAddress = arguments.address,
         .indirectAddressSize = sizeof(command),
         .preprocessAddress = preprocess,
         .preprocessSize = preprocess_size,
         .maxSequenceCount = 1};
   }

   // A ray generation shader that traces nothing: no acceleration structure is needed
   void CreateRays()
   {
      const VkPipelineShaderStageCreateInfo stage = GetStage(VK_SHADER_STAGE_RAYGEN_BIT_KHR, LoadShader("RayGen"), "RayGen");
      const VkRayTracingShaderGroupCreateInfoKHR group = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
         .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
         .generalShader = 0,
         .closestHitShader = VK_SHADER_UNUSED_KHR,
         .anyHitShader = VK_SHADER_UNUSED_KHR,
         .intersectionShader = VK_SHADER_UNUSED_KHR};
      const VkRayTracingPipelineCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
         .stageCount = 1,
         .pStages = &stage,
         .groupCount = 1,
         .pGroups = &group,
         .maxPipelineRayRecursionDepth = 1,
         .layout = pipeline_layout};
      Check(vkCreateRayTracingPipelinesKHR(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &info, nullptr, &rays), "vkCreateRayTracingPipelinesKHR");
      cleanup.push_back([pipeline = rays] { vkDestroyPipeline(device, pipeline, nullptr); });
      constexpr VkDeviceSize ALIGNMENT = 64, HANDLE_SIZE = 32; // The largest base alignment and the only handle size there is
      const Buffer table = CreateToolsBuffer(ALIGNMENT * 2, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true);
      const VkDeviceSize offset = (ALIGNMENT - table.address % ALIGNMENT) % ALIGNMENT;
      Check(vkGetRayTracingShaderGroupHandlesKHR(device, rays, 0, 1, HANDLE_SIZE, table.data + offset), "vkGetRayTracingShaderGroupHandlesKHR");
      rays_table = {table.address + offset, ALIGNMENT, ALIGNMENT};
      rays_set = CreateSet({.storage = rays_output.view});
   }

   Pass extended_pass;
   VkPipeline extended, secondary_first, secondary_last, secondary_compute, query, queried_first, queried_last, buffer, suspended, integer, signed_integers[std::size(SIGNED_FORMATS)], integer_msaa, stencil, rays;
   VkDescriptorSet secondary_set, secondary_compute_set, buffer_set, object_set, rays_set;
   VkCommandBuffer secondary_draws, secondary_dispatch;
   VkQueryPool queries = VK_NULL_HANDLE;
   Buffer constants;
   Image secondary_target = CreateTarget(), secondary_output = CreateOutput(), query_target = CreateTarget(), queried_target = CreateTarget(),
         suspended_target = CreateTarget(), integer_target = CreateImage(VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT), stencil_color = CreateTarget(),
         stencil_target = CreateImage(STENCIL_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT), object_target = CreateTarget(), object_output = CreateOutput(),
         rays_output = CreateOutput();
   Image signed_targets[std::size(SIGNED_FORMATS)], integer_msaa_target = CreateImage(VK_FORMAT_R8_UINT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SAMPLE_COUNT_4_BIT);
   VkShaderEXT objects[3] = {};
   Generated generated, picked;
   VkStridedDeviceAddressRegionKHR rays_table = {};
};

// Passes whose inputs change when the app is told to, for the debug draw's Freeze Inputs
class InputPasses
{
public:
   InputPasses()
   {
      constexpr VkDescriptorSetLayoutBinding IMAGE = {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, ALL_STAGES};
      constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {
         {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, ALL_STAGES}, IMAGE, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, ALL_STAGES}, {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, ALL_STAGES}};
      constexpr VkDescriptorPoolSize SIZES[] = {
         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
      const VkDescriptorSetLayout own_layout = CreateSetLayout(BINDINGS), pushed_layout = CreateSetLayout({&IMAGE, 1}, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
      layout = CreatePipelineLayout({&own_layout, 1}, PUSHED);
      push_layout = CreatePipelineLayout({&pushed_layout, 1}, PUSHED);
      for (uint32_t i = 0; i < SLICES; i++)
      {
         const float value = float(i);
         memcpy(constants.data + VkDeviceSize(i) * SLICE, &value, sizeof(value));
      }
      set = AllocateSet(CreateSetPool(1, SIZES), own_layout);
      const VkDescriptorBufferInfo constants_info = {constants.buffer, 0, 16}, buffer_info = {buffer.buffer, 0, VK_WHOLE_SIZE};
      const VkDescriptorImageInfo output_info = {VK_NULL_HANDLE, output.view, VK_IMAGE_LAYOUT_GENERAL};
      const VkWriteDescriptorSet writes[] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &constants_info},
         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &image_info},
         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &output_info},
         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffer_info}};
      vkUpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);

      constexpr VkDescriptorBindingFlags AFTER_BIND = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
      const VkDescriptorSetLayoutBindingFlagsCreateInfo flags = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = 1, .pBindingFlags = &AFTER_BIND};
      const VkDescriptorSetLayoutCreateInfo late_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .pNext = &flags,
         .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
         .bindingCount = 1,
         .pBindings = &IMAGE};
      const VkDescriptorSetLayout late_set_layout = CREATE(DescriptorSetLayout, late_info);
      const VkDescriptorPoolCreateInfo late_pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
         .maxSets = 1,
         .poolSizeCount = 1,
         .pPoolSizes = &SIZES[1]};
      late_layout = CreatePipelineLayout({&late_set_layout, 1}, PUSHED);
      late_set = AllocateSet(CREATE(DescriptorPool, late_pool), late_set_layout);
      VkWriteDescriptorSet late_write = writes[1];
      late_write.dstSet = late_set;
      vkUpdateDescriptorSets(device, 1, &late_write, 0, nullptr);

      draw = CreatePipeline({.pixel = "InputsPS", .layout = layout});
      pushed = CreatePipeline({.pixel = "PushedPS", .layout = push_layout});
      late = CreatePipeline({.pixel = "LatePS", .layout = late_layout});
      dispatch = ::CreateComputePipeline(layout, LoadShader("InputsCS"), "InputsCS");
   }

   // Two draws and two dispatches with the same state: what is changed of the first one must not reach the second one
   void Record(VkCommandBuffer commands, uint32_t value) const
   {
      const float buffer_value[4] = {float(value) * 100.f}, push_value[4] = {float(value) * 1000.f};
      const VkClearColorValue image_value = {{float(value) * 0.125f}};
      vkCmdUpdateBuffer(commands, buffer.buffer, 0, sizeof(buffer_value), buffer_value);
      Transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      vkCmdClearColorImage(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &image_value, 1, &COLOR_RANGE);
      Transition(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      constexpr VkMemoryBarrier UPDATED = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &UPDATED, 0, nullptr, 0, nullptr);
      const uint32_t offset = value * uint32_t(SLICE);
      vkCmdPushConstants(commands, layout, ALL_STAGES, 0, sizeof(push_value), push_value);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
      BeginRendering(commands, targets[0]);
      Draw(commands, draw);
      vkCmdEndRendering(commands);
      BeginRendering(commands, targets[1]);
      vkCmdDraw(commands, 3, 1, 0, 0);
      vkCmdEndRendering(commands);

      BeginRendering(commands, targets[2]);
      const VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &image_info};
      vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, push_layout, 0, 1, &write);
      Draw(commands, pushed);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, late_layout, 0, 1, &late_set, 0, nullptr);
      Draw(commands, late);
      vkCmdEndRendering(commands);

      vkCmdPushConstants(commands, layout, ALL_STAGES, 0, sizeof(push_value), push_value);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 1, &offset);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, dispatch);
      for (const VkImageLayout from : {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL})
      {
         Transition(commands, output, from, VK_IMAGE_LAYOUT_GENERAL);
         vkCmdDispatch(commands, EXTENT / 8, EXTENT / 8, 1);
      }
   }

   static constexpr uint32_t SLICES = 8;

private:
   static constexpr VkDeviceSize SLICE = 256;
   static constexpr VkPushConstantRange PUSHED = {ALL_STAGES, 0, 16};

   Buffer constants = CreateBuffer(SLICE * SLICES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   Buffer buffer = CreateToolsBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
   Image image = CreateImage(COLOR_FORMAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   Image output = CreateOutput(), targets[3] = {CreateTarget(), CreateTarget(), CreateTarget()};
   VkDescriptorImageInfo image_info = {VK_NULL_HANDLE, image.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   VkPipelineLayout layout, push_layout, late_layout;
   VkDescriptorSet set, late_set;
   VkPipeline draw, pushed, late, dispatch;
};

// The copies and the CPU's writes that the trace lists, each with numbers of its own
class Transfers
{
public:
   Transfers()
   {
      VkImageCreateInfo info = GetImageInfo(EXTENT, EXTENT, COLOR_FORMAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      info.mipLevels = info.arrayLayers = 2;
      for (VkImage& image : images)
         image = CreateBoundImage(info);
      info.mipLevels = info.arrayLayers = 1;
      info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; // Multisampled ones need it
      info.samples = VK_SAMPLE_COUNT_4_BIT;
      multisampled = CreateBoundImage(info);
      info.samples = VK_SAMPLE_COUNT_1_BIT;
      resolved = CreateBoundImage(info);

      // Host visible memory that isn't mapped yet, for one buffer and for two
      const auto create = [](std::span<VkBuffer> buffers) {
         VkMemoryRequirements requirements = {};
         for (VkBuffer& buffer : buffers)
         {
            constexpr VkBufferCreateInfo INFO = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
            buffer = CREATE(Buffer, INFO);
            vkGetBufferMemoryRequirements(device, buffer, &requirements);
         }
         requirements.size = BYTES * 4;
         const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
         cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
         for (size_t i = 0; i < buffers.size(); i++)
            Check(vkBindBufferMemory(device, buffers[i], memory, BYTES * (i + 1)), "vkBindBufferMemory");
         return memory;
      };
      memory = create({&source, 1});
      shared_memory = create(shared);
   }

   void Record(VkCommandBuffer commands) const
   {
      void* data = nullptr;
      Check(vkMapMemory(device, memory, BYTES + 256, 512, 0, &data), "vkMapMemory (a part)");
      memset(data, 0, 512);
      const VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = memory, .offset = BYTES + 256, .size = 256};
      Check(vkFlushMappedMemoryRanges(device, 1, &range), "vkFlushMappedMemoryRanges");
      Check(vkInvalidateMappedMemoryRanges(device, 1, &range), "vkInvalidateMappedMemoryRanges");
      vkUnmapMemory(device, memory);
      Check(vkMapMemory(device, shared_memory, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory (all)");
      vkUnmapMemory(device, shared_memory);

      constexpr VkBufferCopy BUFFER_REGIONS[] = {{16, 32, 64}, {256, 512, 128}};
      vkCmdCopyBuffer(commands, source, target.buffer, 2, BUFFER_REGIONS);
      for (const VkImage image : images)
         ToGeneral(commands, image, VK_IMAGE_LAYOUT_UNDEFINED);
      constexpr VkBufferImageCopy UPLOAD = {.bufferOffset = 128, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 1}, .imageOffset = {8, 16, 0}, .imageExtent = {4, 2, 1}};
      vkCmdCopyBufferToImage(commands, source, images[0], VK_IMAGE_LAYOUT_GENERAL, 1, &UPLOAD);
      ToGeneral(commands, images[0], VK_IMAGE_LAYOUT_GENERAL);
      constexpr VkImageCopy COPY = {{VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 1}, {8, 16, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {1, 2, 0}, {4, 2, 1}};
      vkCmdCopyImage(commands, images[0], VK_IMAGE_LAYOUT_GENERAL, images[1], VK_IMAGE_LAYOUT_GENERAL, 1, &COPY);
      ToGeneral(commands, images[1], VK_IMAGE_LAYOUT_GENERAL);
      constexpr VkImageBlit BLIT = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {32, 16, 1}}, {VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1}, {{4, 0, 0}, {12, 8, 1}}};
      vkCmdBlitImage(commands, images[1], VK_IMAGE_LAYOUT_GENERAL, images[0], VK_IMAGE_LAYOUT_GENERAL, 1, &BLIT, VK_FILTER_NEAREST);

      constexpr VkClearColorValue ZERO = {};
      ToGeneral(commands, multisampled, VK_IMAGE_LAYOUT_UNDEFINED);
      ToGeneral(commands, resolved, VK_IMAGE_LAYOUT_UNDEFINED);
      vkCmdClearColorImage(commands, multisampled, VK_IMAGE_LAYOUT_GENERAL, &ZERO, 1, &COLOR_RANGE);
      ToGeneral(commands, multisampled, VK_IMAGE_LAYOUT_GENERAL);
      constexpr VkImageResolve2 REGION = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2, .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {EXTENT, EXTENT, 1}};
      const VkResolveImageInfo2 resolve = {.sType = VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2,
         .srcImage = multisampled,
         .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .dstImage = resolved,
         .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .regionCount = 1,
         .pRegions = &REGION};
      vkCmdResolveImage2(commands, &resolve);
   }

private:
   // Every layer of it
   static void ToGeneral(VkCommandBuffer commands, VkImage image, VkImageLayout from)
   {
      const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = from,
         .newLayout = VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   }

   static constexpr VkDeviceSize BYTES = 4096;

   VkImage images[2], multisampled, resolved;
   VkBuffer source, shared[2];
   Buffer target = CreateToolsBuffer(BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
   VkDeviceMemory memory, shared_memory;
};

struct Window
{
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   std::vector<Image> images;
   std::vector<VkFramebuffer> framebuffers;
   std::vector<VkSemaphore> rendered; // One per image: a present may still wait on the last one's
   VkSemaphore acquired = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkRenderPass render_pass = VK_NULL_HANDLE;
   uint32_t index = 0;
};

Window CreateWindowAndSwapchain(uint32_t queue_family, bool line_width, std::span<const uint32_t> sharing = {})
{
   const VkSurfaceKHR surface = CreateSurface(CreateAppWindow(L"Luma Vulkan tools test", EXTENT, EXTENT, SW_HIDE), queue_family);
   uint32_t format_count = 64;
   VkSurfaceFormatKHR formats[64] = {};
   vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &format_count, formats);
   constexpr VkFormat FORMAT = VK_FORMAT_B8G8R8A8_UNORM;
   if (std::ranges::none_of(formats, [](const VkSurfaceFormatKHR& format) { return format.format == FORMAT; }))
      Fail("no B8G8R8A8_UNORM surface", format_count);
   VkSwapchainCreateInfoKHR info = GetSwapchainInfo(surface, EXTENT, EXTENT, FORMAT);
   info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   info.imageSharingMode = sharing.empty() ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT;
   info.queueFamilyIndexCount = uint32_t(sharing.size());
   info.pQueueFamilyIndices = sharing.data();
   Window window = {.swapchain = CreateSwapchain(info)};
   const Attachment attachment = {.format = FORMAT, .final_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
   const Subpass subpass = {.color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
   window.render_pass = CreateRenderPass({&attachment, 1}, {&subpass, 1});
   for (const VkImage image : GetSwapchainImages(window.swapchain))
   {
      window.images.push_back({image, CreateView(image, FORMAT, VK_IMAGE_ASPECT_COLOR_BIT)});
      window.framebuffers.push_back(CreateFramebuffer(window.render_pass, EXTENT, EXTENT, {&window.images.back().view, 1}));
      window.rendered.push_back(CreateSemaphoreObject());
   }
   window.acquired = CreateSemaphoreObject();
   window.pipeline = CreatePipeline({.pixel = "PresentPS", .render_pass = window.render_pass, .format = FORMAT, .line_width = line_width});
   return window;
}

// With Luma as a layer: an instance destroyed with the loader's export has to get to the loader, which unloads its layers then
void CheckExports()
{
   const HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
   const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .enabledLayerCount = 1, .ppEnabledLayerNames = &VALIDATION_LAYER};
   VkInstance other = VK_NULL_HANDLE;
   Check(reinterpret_cast<PFN_vkCreateInstance>(GetProcAddress(loader, "vkCreateInstance"))(&info, nullptr, &other), "vkCreateInstance of the loader's exports");
   const bool was_loaded = GetModuleHandleW(L"VkLayer_khronos_validation.dll") != nullptr;
   reinterpret_cast<PFN_vkDestroyInstance>(GetProcAddress(loader, "vkDestroyInstance"))(other, nullptr);
   printf("its layers were %s and %s\n", was_loaded ? "loaded" : "not loaded", GetModuleHandleW(L"VkLayer_khronos_validation.dll") ? "are still there" : "are gone");
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd tools|classic <Luma's vulkan-1.dll or -> [validate] [mistake]", argc);
   const auto has = [&](const char* option) { return std::any_of(argv + 4, argv + argc, [&](const char* argument) { return strcmp(argument, option) == 0; }); };
   tools = strcmp(argv[2], "tools") == 0;
   const bool validate = has("validate"), mistake = has("mistake"), queues = has("queues");
   if (strcmp(argv[3], "-") != 0 && !LoadLibraryA(argv[3]))
      Fail("Luma's vulkan-1.dll", GetLastError());
   if (has("exports"))
      CheckExports();
   CreateInstance("LumaVulkanToolsTest", tools ? VK_API_VERSION_1_3 : VK_API_VERSION_1_0, validate ? &OnMessage : nullptr);
   FindGpu(argv[1]);
   const uint32_t graphics_family = FindGraphicsFamily(), compute_family = FindComputeFamily();
   if (compute_family == UINT32_MAX)
      Fail("no compute queue family", 0);

   const uint32_t used_families[] = {graphics_family, compute_family};
   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(graphics_family), GetQueueInfo(compute_family)};
   std::vector<const char*> device_extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   if (tools)
      device_extensions.insert(device_extensions.end(),
         {VK_EXT_SHADER_OBJECT_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME, VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME,
            VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
            VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME});
   VkPhysicalDeviceRayTracingPipelineFeaturesKHR rays = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, .rayTracingPipeline = VK_TRUE};
   VkPhysicalDeviceAccelerationStructureFeaturesKHR structures = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &rays, .accelerationStructure = VK_TRUE};
   VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT generated = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT, .pNext = &structures, .deviceGeneratedCommands = VK_TRUE};
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .pNext = &generated, .maintenance5 = VK_TRUE};
   VkPhysicalDeviceShaderObjectFeaturesEXT objects = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT, .pNext = &maintenance5, .shaderObject = VK_TRUE};
   VkPhysicalDeviceVulkan12Features features12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &objects, .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE, .bufferDeviceAddress = VK_TRUE};
   VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
   const VkPhysicalDeviceFeatures features = {.sampleRateShading = VK_TRUE, .shaderInt64 = tools};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = tools ? &features13 : nullptr,
      .queueCreateInfoCount = 2,
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = uint32_t(device_extensions.size()),
      .ppEnabledExtensionNames = device_extensions.data(),
      .pEnabledFeatures = &features});
   if (tools)
   {
      VkPhysicalDeviceDeviceGeneratedCommandsPropertiesEXT generated_limits = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_PROPERTIES_EXT};
      VkPhysicalDeviceProperties2 limits = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &generated_limits};
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"))(physical_device, &limits);
      picks_pipelines = (generated_limits.supportedIndirectCommandsShaderStagesPipelineBinding & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
      VK_TOOLS_FUNCTIONS(LOAD_DEVICE)
   }
   const VkQueue graphics_queue = GetQueue(graphics_family), compute_queue = GetQueue(compute_family);

   // One layout for every pass: a shader reads what its set has
   constexpr VkDescriptorType TYPES[] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
      VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT};
   std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
   std::vector<VkDescriptorPoolSize> pool_sizes;
   constexpr uint32_t MAX_SETS = 16;
   for (const VkDescriptorType type : TYPES)
   {
      const bool of_pixels = type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
      layout_bindings.push_back({uint32_t(layout_bindings.size()), type, 1, of_pixels ? VkShaderStageFlags(VK_SHADER_STAGE_FRAGMENT_BIT) : ALL_STAGES, nullptr});
      pool_sizes.push_back({type, MAX_SETS});
   }
   set_layout = CreateSetLayout(layout_bindings);
   descriptor_pool = CreateSetPool(MAX_SETS, pool_sizes);
   pipeline_layout = CreatePipelineLayout({&set_layout, 1}, {ALL_STAGES, 0, 16});
   vertex_shader = LoadShader("FullscreenVS");

   std::vector<Window> windows;
   for (uint32_t i = 0; i < WINDOWS; i++)
   {
      const std::span<const uint32_t> sharing = queues && i > 0 ? std::span<const uint32_t>(used_families) : std::span<const uint32_t>();
      windows.push_back(CreateWindowAndSwapchain(queues ? compute_family : graphics_family, mistake, sharing));
   }

   const VkCommandPool graphics_pool = CreateCommandPool(graphics_family);
   const VkCommandBuffer commands = AllocateCommands(graphics_pool), compute_commands = AllocateCommands(CreateCommandPool(compute_family));
   const VkFence fence = CreateFence();

   const ClassicPasses classic_passes;
   std::unique_ptr<ToolsPasses> tools_passes = tools ? std::make_unique<ToolsPasses>(classic_passes.multisampled, graphics_pool) : nullptr;
   const std::unique_ptr<const InputPasses> input_passes = tools ? std::make_unique<InputPasses>() : nullptr;
   const std::unique_ptr<const Transfers> transfers = tools ? std::make_unique<Transfers>() : nullptr;
   // A depth the compute queue reads
   const Image shared_depth =
      CreateImage(DEPTH_FORMAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SAMPLE_COUNT_1_BIT, used_families);
   const Image compute_output = CreateOutput();
   const VkDescriptorSet compute_set = CreateSet({.sampled = shared_depth.view, .storage = compute_output.view});
   const VkPipeline compute_pipeline = CreateComputePipeline("DepthCS");
   const VkSemaphore drawn = CreateSemaphoreObject();
   std::vector<VkSemaphore> handed_over; // Like Window::rendered
   for (size_t i = 0; i < windows[0].images.size(); i++)
      handed_over.push_back(CreateSemaphoreObject());
   // Gives the first window's image from the graphics family to the compute one: once on each queue
   const auto hand_over = [&](VkCommandBuffer used_commands) {
      const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = used_commands == commands ? VkAccessFlags(VK_ACCESS_MEMORY_WRITE_BIT) : 0,
         .dstAccessMask = used_commands == commands ? 0 : VkAccessFlags(VK_ACCESS_MEMORY_READ_BIT),
         .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
         .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
         .srcQueueFamilyIndex = graphics_family,
         .dstQueueFamilyIndex = compute_family,
         .image = windows[0].images[windows[0].index].image,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(used_commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   };

   std::mutex graphics_mutex;
   std::atomic<uint32_t> batches = 0;
   std::atomic<bool> slow = false, stall = false;
   std::atomic<uint32_t> input = 1;
   std::thread([&] {
      for (int command = getchar(); command != EOF; command = getchar())
      {
         if (command == 's')
            slow = !slow;
         else if (command == 'h')
            stall = true;
         else if (command == 'i')
            input = std::min(input + 1, InputPasses::SLICES - 1);
      }
      quit = true;
   }).detach();
   float longest_batch = 0.f; // Milliseconds
   uint32_t seen_batches = 0;
   std::jthread submitter;
   if (queues)
   {
      submitter = std::jthread([&](std::stop_token stop) {
         while (!stop.stop_requested())
         {
            const auto start = std::chrono::steady_clock::now();
            {
               std::scoped_lock lock(graphics_mutex);
               const VkSubmitInfo nothing = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
               Check(vkQueueSubmit(graphics_queue, 1, &nothing, VK_NULL_HANDLE), "vkQueueSubmit (thread)");
               if (batches % 64 == 0)
                  Check(vkQueueWaitIdle(graphics_queue), "vkQueueWaitIdle");
            }
            longest_batch = std::max(longest_batch, std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count());
            batches++;
            batches.notify_one();
            std::this_thread::yield();
         }
      });
   }
   printf("ready\n");
   fflush(stdout);

   uint32_t frame_index = 0;
   for (; !quit && validation_errors <= 100; frame_index++)
   {
      PumpMessages();
      if (slow)
         Sleep(20); // Frames whose time is known
      if (stall.exchange(false))
      {
         Sleep(300);
         CreateComputePipeline("DepthCS");
      }
      Begin(commands);
      classic_passes.Record(commands);
      if (tools)
      {
         tools_passes->Record(commands);
         input_passes->Record(commands, input);
         transfers->Record(commands);
      }
      Transition(commands, shared_depth, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkClearDepthStencilValue depth_value = {.depth = 0.25f};
      const VkImageSubresourceRange depth_range = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
      vkCmdClearDepthStencilImage(commands, shared_depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &depth_value, 1, &depth_range);
      Transition(commands, shared_depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      std::vector<VkSemaphore> waits, signals;
      std::vector<VkSwapchainKHR> swapchains;
      std::vector<uint32_t> indices;
      for (Window& window : windows)
      {
         Check(vkAcquireNextImageKHR(device, window.swapchain, UINT64_MAX, window.acquired, VK_NULL_HANDLE, &window.index), "vkAcquireNextImageKHR");
         BeginPass(commands, {window.render_pass, window.framebuffers[window.index]}, 1);
         // The second window has the first one's channels in reverse
         const float tints[WINDOWS][4] = {{0.75f, 0.5f, 0.25f, 1.f}, {0.25f, 0.5f, 0.75f, 1.f}};
         vkCmdPushConstants(commands, pipeline_layout, ALL_STAGES, 0, 16, tints[indices.size()]);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, window.pipeline);
         if (mistake)
         {
            vkCmdSetLineWidth(commands, 2.f); // The feature it needs isn't enabled
            vkCmdSetLineWidth(commands, 1.f); // No draw uses it
         }
         vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRenderPass(commands);
         waits.push_back(window.acquired);
         signals.push_back(window.rendered[window.index]);
         swapchains.push_back(window.swapchain);
         indices.push_back(window.index);
      }
      if (queues)
         hand_over(commands);
      End(commands);
      Begin(compute_commands);
      if (queues)
         hand_over(compute_commands);
      Transition(compute_commands, compute_output, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      Bind(compute_commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute_set);
      vkCmdBindPipeline(compute_commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute_pipeline);
      vkCmdDispatch(compute_commands, EXTENT / 8, EXTENT / 8, 1);
      End(compute_commands);

      signals.push_back(drawn);
      const std::vector<VkPipelineStageFlags> wait_stages(waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = uint32_t(waits.size()),
         .pWaitSemaphores = waits.data(),
         .pWaitDstStageMask = wait_stages.data(),
         .commandBufferCount = 1,
         .pCommandBuffers = &commands,
         .signalSemaphoreCount = uint32_t(signals.size()),
         .pSignalSemaphores = signals.data()};
      {
         std::scoped_lock lock(graphics_mutex);
         Check(vkQueueSubmit(graphics_queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
      }
      const VkSubmitInfo compute_submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &drawn,
         .pWaitDstStageMask = wait_stages.data(),
         .commandBufferCount = 1,
         .pCommandBuffers = &compute_commands,
         .signalSemaphoreCount = queues ? 1u : 0u,
         .pSignalSemaphores = &handed_over[windows[0].index]};
      Check(vkQueueSubmit(compute_queue, 1, &compute_submit, fence), "vkQueueSubmit (compute)");
      std::vector<VkSemaphore> presented(signals.begin(), signals.begin() + WINDOWS);
      if (queues)
         presented.push_back(handed_over[windows[0].index]);
      if (queues)
      {
         batches.wait(seen_batches); // Every present has the other thread at work, however few cores are free
         seen_batches = batches;
      }
      std::vector<VkResult> results(WINDOWS, VK_NOT_READY);
      const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
         .waitSemaphoreCount = uint32_t(presented.size()),
         .pWaitSemaphores = presented.data(),
         .swapchainCount = WINDOWS,
         .pSwapchains = swapchains.data(),
         .pImageIndices = indices.data(),
         .pResults = results.data()};
      Check(vkQueuePresentKHR(queues ? compute_queue : graphics_queue, &present), "vkQueuePresentKHR");
      for (const VkResult result : results)
         Check(result, "a swapchain's present");
      // One frame in flight: the passes share their images
      WaitAndReset(fence);
   }

   if (submitter.joinable())
   {
      submitter.request_stop();
      submitter.join();
      printf("%u batches of the other thread in %u frames, the longest took %.1f ms\n", batches.load(), frame_index, longest_batch);
   }
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   for (const Window& window : windows)
      vkDestroySwapchainKHR(device, window.swapchain, nullptr);
   DestroyDevice();
   printf("%u frames, %d validation errors\n", frame_index, validation_errors.load());
   printf(validation_errors == 0 ? "PASSED\n" : "FAILED: validation\n");
   fflush(stdout);
   ExitProcess(validation_errors == 0 ? 0 : 1);
}
