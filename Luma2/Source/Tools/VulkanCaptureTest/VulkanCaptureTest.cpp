// A presenting Vulkan 1.0 app in the way of DOOM (2016): classic render passes, descriptor sets, a compute queue, command buffers submitted in
// another order than they were recorded in. Luma's vulkan-1.dll is loaded into it and Check.py reads its frames through the dev MCP.
// The modern mode draws the same with what 1.3 and 1.4 brought: dynamic rendering and state, submit2, push descriptors.
// Usage: VulkanCaptureTest.exe nvidia|amd classic|modern <Luma's vulkan-1.dll or -> [validate]. Runs until its stdin closes. Exit code: 0 without errors.

#include <array>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <Windows.h>

#include "VulkanApp.hpp"

namespace {
constexpr uint32_t WIDTH = 640, HEIGHT = 360, COMPUTE_SIZE = 64;
constexpr uint32_t FRAMES_IN_FLIGHT = 2;
constexpr VkFormat SCENE_FORMAT = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT;
constexpr VkFormat COMPUTE_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;

// clang-format off
#define VK_MODERN_FUNCTIONS(X) \
   X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkQueueSubmit2) X(vkCmdPushDescriptorSetKHR) X(vkCmdPushDescriptorSetWithTemplateKHR) \
   X(vkCreateDescriptorUpdateTemplate) X(vkDestroyDescriptorUpdateTemplate) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetPrimitiveTopology) X(vkCmdSetDepthTestEnable) \
   X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) X(vkMapMemory2KHR)
// clang-format on
VK_MODERN_FUNCTIONS(DECLARE)

bool modern = false;
bool dedicated = false; // Each image has its own memory, through NVIDIA's old extension: DOOM's render targets

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

struct Scene
{
   float color[4];
   float scale[4];
   uint32_t frame;
   uint32_t padding[3];
};

constexpr VkDeviceSize SCENE_STRIDE = 256; // The largest minUniformBufferOffsetAlignment there is

// Without the transfer source usage: reading these back needs Luma to add it
Image CreateImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
   const VkDedicatedAllocationImageCreateInfoNV dedicated_info = {.sType = VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_IMAGE_CREATE_INFO_NV, .dedicatedAllocation = VK_TRUE};
   VkImageCreateInfo info = GetImageInfo(width, height, format, usage);
   if (dedicated)
      info.pNext = &dedicated_info;
   const VkImage image = CREATE(Image, info);
   const VkDedicatedAllocationMemoryAllocateInfoNV memory_info = {.sType = VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_MEMORY_ALLOCATE_INFO_NV, .image = image};
   BindOwnMemory(image, dedicated ? &memory_info : nullptr);
   if (usage == VK_IMAGE_USAGE_TRANSFER_DST_BIT) // A view needs a usage of its own
      return {.image = image};
   return {.image = image, .view = CreateView(image, format, aspect)};
}

Buffer CreateUniformBuffer(VkDeviceSize size)
{
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
   Buffer buffer = {.buffer = CREATE(Buffer, info)};
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer.buffer, &requirements);
   // Bound at an offset, as a game's suballocations are
   const VkDeviceSize offset = requirements.alignment * 4;
   requirements.size += offset;
   const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindBufferMemory(device, buffer.buffer, memory, offset), "vkBindBufferMemory");
   void* mapped = nullptr;
   const VkMemoryMapInfoKHR map = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .memory = memory, .size = VK_WHOLE_SIZE};
   Check(modern ? vkMapMemory2KHR(device, &map, &mapped) : vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
   buffer.data = static_cast<std::byte*>(mapped) + offset;
   return buffer;
}

VkRenderPass CreateRenderPass(VkFormat format, VkImageLayout final_layout, bool depth)
{
   const VkAttachmentDescription attachments[] = {
      {.format = format,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = final_layout},
      // Not stored: reading it back needs Luma to store it
      {.format = DEPTH_FORMAT,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
   };
   const VkAttachmentReference color_reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkAttachmentReference depth_reference = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color_reference,
      .pDepthStencilAttachment = depth ? &depth_reference : nullptr};
   constexpr VkPipelineStageFlags OUTPUT_STAGES =
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   constexpr VkAccessFlags OUTPUT_ACCESS = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   const VkSubpassDependency dependencies[] = {
      {VK_SUBPASS_EXTERNAL, 0, OUTPUT_STAGES, OUTPUT_STAGES, OUTPUT_ACCESS,
         OUTPUT_ACCESS | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, 0},
      {0, VK_SUBPASS_EXTERNAL, OUTPUT_STAGES, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, OUTPUT_ACCESS,
         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, 0},
   };
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = depth ? 2u : 1u,
      .pAttachments = attachments,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = dependencies};
   return CREATE(RenderPass, info);
}

VkPipeline CreateGraphicsPipeline(VkPipelineLayout layout, VkRenderPass render_pass, VkShaderModule vertex, VkShaderModule pixel, const char* pixel_entry, bool depth,
   bool additive, VkFormat color_format)
{
   GraphicsPipelineState state(
      layout, modern ? VK_NULL_HANDLE : render_pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "FullscreenVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, pixel, pixel_entry));
   state.depth_stencil.depthTestEnable = state.depth_stencil.depthWriteEnable = depth;
   state.depth_stencil.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
   state.targets[0] = {.blendEnable = additive,
      .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
      .colorWriteMask = 0xF};
   if (!modern)
      return state.Create();
   constexpr VkDynamicState STATES[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
      VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
   state.dynamic.dynamicStateCount = uint32_t(std::size(STATES));
   state.dynamic.pDynamicStates = STATES;
   state.viewports.viewportCount = state.viewports.scissorCount = 0;
   const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &color_format,
      .depthAttachmentFormat = depth ? DEPTH_FORMAT : VK_FORMAT_UNDEFINED};
   state.info.pNext = &rendering;
   return state.Create();
}

// What the draws use, set through 1.3's dynamic state in the modern mode: the pipelines were made with other values
void SetState(VkCommandBuffer commands, bool depth)
{
   const VkViewport viewport = {0.f, 0.f, float(WIDTH), float(HEIGHT), 0.f, 1.f};
   const VkRect2D scissor = {{0, 0}, {WIDTH, HEIGHT}};
   if (!modern)
   {
      vkCmdSetViewport(commands, 0, 1, &viewport);
      vkCmdSetScissor(commands, 0, 1, &scissor);
      return;
   }
   vkCmdSetViewportWithCount(commands, 1, &viewport);
   vkCmdSetScissorWithCount(commands, 1, &scissor);
   vkCmdSetCullMode(commands, VK_CULL_MODE_BACK_BIT);
   vkCmdSetFrontFace(commands, VK_FRONT_FACE_CLOCKWISE);
   vkCmdSetPrimitiveTopology(commands, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   vkCmdSetDepthTestEnable(commands, depth);
   vkCmdSetDepthWriteEnable(commands, depth);
   vkCmdSetDepthCompareOp(commands, VK_COMPARE_OP_LESS_OR_EQUAL);
}

struct FrameObjects
{
   VkCommandBuffer scene = VK_NULL_HANDLE;
   VkCommandBuffer final = VK_NULL_HANDLE;
   VkCommandBuffer secondary = VK_NULL_HANDLE;
   VkCommandBuffer compute = VK_NULL_HANDLE;
   VkSemaphore acquired = VK_NULL_HANDLE;
   VkSemaphore computed = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
};

} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd classic|modern <Luma's vulkan-1.dll or -> [validate]", argc);
   modern = strcmp(argv[2], "modern") == 0;
   dedicated = !modern && strcmp(argv[1], "nvidia") == 0;
   imports_functions = !modern; // As DOOM does
   const bool validate = argc > 4 && strcmp(argv[4], "validate") == 0;
   if (strcmp(argv[3], "-") != 0 && !LoadLibraryA(argv[3]))
      Fail("Luma's vulkan-1.dll", GetLastError());

   CreateInstance("DOOM", modern ? VK_API_VERSION_1_3 : VK_API_VERSION_1_0, validate ? &OnMessage : nullptr);
   FindGpu(argv[1]);
   const uint32_t graphics_family = FindGraphicsFamily();
   uint32_t compute_family = FindComputeFamily();
   // NVIDIA hides it from DOOM, by the exe's name: one queue does everything then
   if (compute_family == UINT32_MAX)
      compute_family = graphics_family;
   const VkSurfaceKHR surface = CreateSurface(CreateAppWindow(L"Luma Vulkan capture test", WIDTH, HEIGHT, SW_HIDE), graphics_family);

   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(graphics_family), GetQueueInfo(compute_family)};
   std::vector<const char*> device_extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   if (modern)
      device_extensions.insert(device_extensions.end(), {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME});
   if (dedicated)
      device_extensions.push_back(VK_NV_DEDICATED_ALLOCATION_EXTENSION_NAME);
   VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = modern ? &features13 : nullptr,
      .queueCreateInfoCount = compute_family == graphics_family ? 1u : 2u,
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = uint32_t(device_extensions.size()),
      .ppEnabledExtensionNames = device_extensions.data()});
   if (modern)
   {
      VK_MODERN_FUNCTIONS(LOAD_DEVICE)
   }
   const VkQueue graphics_queue = GetQueue(graphics_family), compute_queue = GetQueue(compute_family);

   VkSwapchainCreateInfoKHR swapchain_info = GetSwapchainInfo(surface, WIDTH, HEIGHT);
   swapchain_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   const VkSwapchainKHR swapchain = CreateSwapchain(swapchain_info);
   const std::vector<VkImage> swapchain_images = GetSwapchainImages(swapchain);

   const Image scene_target = CreateImage(WIDTH, HEIGHT, SCENE_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   const Image depth_target = CreateImage(WIDTH, HEIGHT, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
   const Image history = CreateImage(WIDTH, HEIGHT, SCENE_FORMAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   const Image compute_target = CreateImage(COMPUTE_SIZE, COMPUTE_SIZE, COMPUTE_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   const Buffer constants = CreateUniformBuffer(SCENE_STRIDE * FRAMES_IN_FLIGHT);

   const VkRenderPass scene_pass = CreateRenderPass(SCENE_FORMAT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
   const VkRenderPass final_pass = CreateRenderPass(swapchain_info.imageFormat, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, false);
   const VkFramebuffer scene_framebuffer = CreateFramebuffer(scene_pass, WIDTH, HEIGHT, std::array{scene_target.view, depth_target.view});
   std::vector<VkFramebuffer> final_framebuffers;
   std::vector<VkImageView> final_views;
   std::vector<VkSemaphore> rendered; // One per image: a present may still wait on the last one's
   for (const VkImage image : swapchain_images)
   {
      final_views.push_back(CreateView(image, swapchain_info.imageFormat));
      final_framebuffers.push_back(CreateFramebuffer(final_pass, WIDTH, HEIGHT, {&final_views.back(), 1}));
      rendered.push_back(CreateSemaphoreObject());
   }

   const VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   const VkSampler sampler = CREATE(Sampler, sampler_info);

   // Pushed descriptors can't be dynamic
   const VkDescriptorType constants_type = modern ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   const VkDescriptorSetLayoutBinding set0_bindings[] = {
      {0, constants_type, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
   };
   const VkDescriptorSetLayoutBinding set1_binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
   const VkDescriptorSetLayout set_layouts[] = {CreateSetLayout(set0_bindings, modern ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u), CreateSetLayout({&set1_binding, 1})};
   const VkDescriptorPoolSize pool_sizes[] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
   const VkDescriptorPool descriptor_pool = CreateSetPool(2, pool_sizes);
   const VkDescriptorSet sets[] = {modern ? VK_NULL_HANDLE : AllocateSet(descriptor_pool, set_layouts[0]), AllocateSet(descriptor_pool, set_layouts[1])};
   const VkDescriptorBufferInfo buffer_info = {constants.buffer, 0, sizeof(Scene)};
   const VkDescriptorImageInfo source_info = {VK_NULL_HANDLE, scene_target.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   const VkDescriptorImageInfo descriptor_sampler_info = {sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
   const VkDescriptorImageInfo storage_info = {VK_NULL_HANDLE, compute_target.view, VK_IMAGE_LAYOUT_GENERAL};
   const VkWriteDescriptorSet writes[] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &buffer_info, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &source_info, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[0], 2, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &descriptor_sampler_info, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &storage_info, nullptr, nullptr},
   };
   if (modern)
      vkUpdateDescriptorSets(device, 1, &writes[3], 0, nullptr);
   else
      vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);

   const VkPipelineLayout pipeline_layout = CreatePipelineLayout(set_layouts, {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16});
   // Not compatible with it: a set bound with this one unbinds those above
   const VkPipelineLayout other_layout = CreatePipelineLayout({&set_layouts[1], 1});

   // The descriptors as the final pass pushes them
   struct Pushed
   {
      VkDescriptorImageInfo source;
      VkDescriptorImageInfo sampler;
   };

   VkDescriptorUpdateTemplate push_template = VK_NULL_HANDLE;
   if (modern)
   {
      const VkDescriptorUpdateTemplateEntry entries[] = {
         {1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, offsetof(Pushed, source), 0},
         {2, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, offsetof(Pushed, sampler), 0},
      };
      const VkDescriptorUpdateTemplateCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
         .descriptorUpdateEntryCount = 2,
         .pDescriptorUpdateEntries = entries,
         .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
         .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .pipelineLayout = pipeline_layout,
         .set = 0};
      push_template = CREATE(DescriptorUpdateTemplate, info);
   }

   const VkShaderModule vertex_shader = LoadOwnShader("FullscreenVS");
   const VkShaderModule scene_shader = LoadOwnShader("ScenePS"), add_shader = LoadOwnShader("AddPS"), final_shader = LoadOwnShader("FinalPS"), fill_shader = LoadOwnShader("FillCS");
   const VkPipeline scene_pipeline = CreateGraphicsPipeline(pipeline_layout, scene_pass, vertex_shader, scene_shader, "ScenePS", true, false, SCENE_FORMAT);
   const VkPipeline add_pipeline = CreateGraphicsPipeline(pipeline_layout, scene_pass, vertex_shader, add_shader, "AddPS", true, true, SCENE_FORMAT);
   const VkPipeline final_pipeline = CreateGraphicsPipeline(pipeline_layout, final_pass, vertex_shader, final_shader, "FinalPS", false, false, swapchain_info.imageFormat);
   const VkPipeline compute_pipeline = CreateComputePipeline(pipeline_layout, fill_shader, "FillCS");
   // As games do: Luma's copies of the pipelines are made after this
   for (const VkShaderModule shader : {vertex_shader, scene_shader, add_shader, final_shader, fill_shader})
      vkDestroyShaderModule(device, shader, nullptr);

   const VkCommandPool pools[] = {CreateCommandPool(graphics_family), CreateCommandPool(compute_family)};
   FrameObjects frames[FRAMES_IN_FLIGHT];
   for (FrameObjects& frame : frames)
   {
      frame.scene = AllocateCommands(pools[0]);
      frame.final = AllocateCommands(pools[0]);
      frame.secondary = AllocateCommands(pools[0], VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      frame.compute = AllocateCommands(pools[1]);
      frame.acquired = CreateSemaphoreObject();
      frame.computed = CreateSemaphoreObject();
      frame.fence = CreateFence(VK_FENCE_CREATE_SIGNALED_BIT);
   }

   WatchStdin();
   printf("ready\n");
   fflush(stdout);

   const VkRect2D scissor = {{0, 0}, {WIDTH, HEIGHT}};
   const auto begin_scene = [&](const FrameObjects& frame) {
      Begin(frame.scene);
      const VkClearValue scene_clears[] = {{.color = {{0.f, 0.f, 0.f, 0.f}}}, {.depthStencil = {1.f, 0}}};
      const VkRenderPassBeginInfo scene_begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = scene_pass,
         .framebuffer = scene_framebuffer,
         .renderArea = scissor,
         .clearValueCount = 2,
         .pClearValues = scene_clears};
      const VkRenderingAttachmentInfo scene_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = scene_target.view,
         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .clearValue = scene_clears[0]};
      // Not stored, as in the render pass
      const VkRenderingAttachmentInfo depth_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = depth_target.view,
         .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .clearValue = scene_clears[1]};
      const VkRenderingInfo scene_rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .renderArea = scissor,
         .layerCount = 1,
         .colorAttachmentCount = 1,
         .pColorAttachments = &scene_attachment,
         .pDepthAttachment = &depth_attachment};
      if (modern)
      {
         Transition(frame.scene, scene_target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         Transition(frame.scene, depth_target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
         vkCmdBeginRendering(frame.scene, &scene_rendering);
      }
      else
         vkCmdBeginRenderPass(frame.scene, &scene_begin, VK_SUBPASS_CONTENTS_INLINE);
   };
   std::optional<uint32_t> to_present;
   uint32_t frame_index = 0;
   for (; !quit; frame_index++)
   {
      PumpMessages();
      const uint32_t slot = frame_index % FRAMES_IN_FLIGHT;
      FrameObjects& frame = frames[slot];
      WaitAndReset(frame.fence);
      // The last frame is presented with this one's scene pass begun, as an engine that records on its own thread does. A read asked for
      // in between finds the pass begun without it.
      begin_scene(frame);
      Sleep(4);
      if (to_present)
         Present(graphics_queue, swapchain, *to_present, rendered[*to_present]);
      uint32_t image_index = 0;
      Check(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, frame.acquired, VK_NULL_HANDLE, &image_index), "vkAcquireNextImageKHR");

      const uint32_t dynamic_offset = uint32_t(SCENE_STRIDE) * slot;
      const VkDescriptorSet scene_sets[] = {sets[0]};

      // Recorded before the scene, submitted after it
      Begin(frame.final);
      const VkClearValue final_clear = {.color = {{0.f, 0.f, 0.f, 1.f}}};
      const VkRenderPassBeginInfo final_begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = final_pass,
         .framebuffer = final_framebuffers[image_index],
         .renderArea = scissor,
         .clearValueCount = 1,
         .pClearValues = &final_clear};
      const VkRenderingAttachmentInfo final_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = final_views[image_index],
         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .clearValue = final_clear};
      const VkRenderingInfo final_rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
         .renderArea = scissor,
         .layerCount = 1,
         .colorAttachmentCount = 1,
         .pColorAttachments = &final_attachment};
      if (modern)
      {
         Transition(frame.final, swapchain_images[image_index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         vkCmdBeginRendering(frame.final, &final_rendering);
      }
      else
         vkCmdBeginRenderPass(frame.final, &final_begin, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
      const VkCommandBufferInheritanceRenderingInfo rendering_inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
         .flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
         .colorAttachmentCount = 1,
         .pColorAttachmentFormats = &swapchain_info.imageFormat,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
         .pNext = modern ? &rendering_inheritance : nullptr,
         .renderPass = modern ? VK_NULL_HANDLE : final_pass,
         .framebuffer = modern ? VK_NULL_HANDLE : final_framebuffers[image_index]};
      Begin(frame.secondary, &inheritance);
      vkCmdBindPipeline(frame.secondary, VK_PIPELINE_BIND_POINT_GRAPHICS, final_pipeline);
      const Pushed pushed = {source_info, descriptor_sampler_info};
      if (modern)
         vkCmdPushDescriptorSetWithTemplateKHR(frame.secondary, push_template, pipeline_layout, 0, &pushed);
      else
         vkCmdBindDescriptorSets(frame.secondary, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, scene_sets, 1, &dynamic_offset);
      const float final_tint[4] = {0.5f, 0.5f, 0.5f, 1.f};
      vkCmdPushConstants(frame.secondary, pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(final_tint), final_tint);
      SetState(frame.secondary, false);
      vkCmdDraw(frame.secondary, 3, 1, 0, 0);
      End(frame.secondary);
      vkCmdExecuteCommands(frame.final, 1, &frame.secondary);
      if (modern)
      {
         vkCmdEndRendering(frame.final);
         Transition(frame.final, swapchain_images[image_index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
      }
      else
         vkCmdEndRenderPass(frame.final);
      End(frame.final);

      SetState(frame.scene, true);
      const VkDescriptorBufferInfo pushed_buffer = {constants.buffer, dynamic_offset, sizeof(Scene)};
      const VkWriteDescriptorSet pushed_write = {
         VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &pushed_buffer, nullptr};
      if (modern)
         vkCmdPushDescriptorSetKHR(frame.scene, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &pushed_write);
      else
         vkCmdBindDescriptorSets(frame.scene, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, scene_sets, 1, &dynamic_offset);
      vkCmdBindPipeline(frame.scene, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_pipeline);
      vkCmdDraw(frame.scene, 3, 1, 0, 0);
      const float add_tint[4] = {0.25f, 0.f, 0.f, 0.f};
      vkCmdPushConstants(frame.scene, pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(add_tint), add_tint);
      vkCmdBindPipeline(frame.scene, VK_PIPELINE_BIND_POINT_GRAPHICS, add_pipeline);
      vkCmdDraw(frame.scene, 3, 1, 0, 0);
      if (modern)
      {
         vkCmdEndRendering(frame.scene);
         Transition(frame.scene, scene_target.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      }
      else
         vkCmdEndRenderPass(frame.scene);
      Transition(frame.scene, history.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkClearColorValue history_clear = {{0.125f, 0.f, 0.f, 0.f}};
      vkCmdClearColorImage(frame.scene, history.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &history_clear, 1, &COLOR_RANGE);
      End(frame.scene);

      Begin(frame.compute);
      Transition(frame.compute, compute_target.image, frame_index == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdBindPipeline(frame.compute, VK_PIPELINE_BIND_POINT_COMPUTE, compute_pipeline);
      vkCmdBindDescriptorSets(frame.compute, VK_PIPELINE_BIND_POINT_COMPUTE, other_layout, 0, 1, &sets[1], 0, nullptr);
      vkCmdBindDescriptorSets(frame.compute, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 1, 1, &sets[1], 0, nullptr);
      vkCmdDispatch(frame.compute, COMPUTE_SIZE / 8, COMPUTE_SIZE / 8, 1);
      End(frame.compute);

      // After the draws that read it were recorded: a capture that reads the buffer while they are gets the last frame's
      const Scene scene = {.color = {1.f, 0.5f, 0.25f, 1.f}, .scale = {0.5f, 0.f, 0.f, 0.f}, .frame = frame_index, .padding = {}};
      memcpy(constants.data + dynamic_offset, &scene, sizeof(scene));

      const VkSubmitInfo compute_submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .commandBufferCount = 1,
         .pCommandBuffers = &frame.compute,
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &frame.computed};
      Check(vkQueueSubmit(compute_queue, 1, &compute_submit, VK_NULL_HANDLE), "vkQueueSubmit (compute)");
      const VkCommandBuffer graphics_commands[] = {frame.scene, frame.final};
      const VkSemaphore waits[] = {frame.acquired, frame.computed};
      const VkPipelineStageFlags wait_stages[] = {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
      const VkSubmitInfo graphics_submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = 2,
         .pWaitSemaphores = waits,
         .pWaitDstStageMask = wait_stages,
         .commandBufferCount = 2,
         .pCommandBuffers = graphics_commands,
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &rendered[image_index]};
      const auto semaphore = [](VkSemaphore handle) {
         return VkSemaphoreSubmitInfo{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = handle, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
      };
      const VkSemaphoreSubmitInfo waits2[] = {semaphore(frame.acquired), semaphore(frame.computed)};
      const VkSemaphoreSubmitInfo signal2 = semaphore(rendered[image_index]);
      const VkCommandBufferSubmitInfo commands2[] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = frame.scene},
         {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = frame.final}};
      const VkSubmitInfo2 graphics_submit2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
         .waitSemaphoreInfoCount = 2,
         .pWaitSemaphoreInfos = waits2,
         .commandBufferInfoCount = 2,
         .pCommandBufferInfos = commands2,
         .signalSemaphoreInfoCount = 1,
         .pSignalSemaphoreInfos = &signal2};
      Check(modern ? vkQueueSubmit2(graphics_queue, 1, &graphics_submit2, frame.fence) : vkQueueSubmit(graphics_queue, 1, &graphics_submit, frame.fence), "vkQueueSubmit");
      to_present = image_index;
      if (validation_errors > 100)
         break;
   }

   DestroyDevice(swapchain);
   printf("%u frames, %d validation errors\n", frame_index, validation_errors.load());
   printf(validation_errors == 0 ? "PASSED\n" : "FAILED: validation\n");
   fflush(stdout);
   ExitProcess(validation_errors == 0 ? 0 : 1);
}
