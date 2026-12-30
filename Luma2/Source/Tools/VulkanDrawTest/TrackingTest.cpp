// What Luma follows of a game's commands so that its passes fit between them: first in the module alone, then with commands that the validation layer
// checks before the driver gets them.
// Usage: TrackingTest.exe nvidia|amd <the module's vulkan-1.dll> [dred|cost|lose], or TrackingTest.exe nvidia|amd none [<way> [<step>]]. Exit code: the failures. "none" does
// what Luma does around its passes without it, one of the ways back from them at a time, from a step on (Check.py).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Shaders/Vulkan/VulkanOtherShaders.hpp"
#include "Tracking.hpp"

namespace {
// clang-format off
#define VK_TRACKING_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindVertexBuffers2) X(vkCmdBeginConditionalRenderingEXT) X(vkCmdEndConditionalRenderingEXT) \
   X(vkCmdBeginTransformFeedbackEXT) X(vkCmdEndTransformFeedbackEXT) X(vkCmdSetRenderingAttachmentLocationsKHR) X(vkCmdSetRenderingInputAttachmentIndicesKHR) \
   X(vkCreateDescriptorUpdateTemplate) X(vkDestroyDescriptorUpdateTemplate) X(vkCmdPushDescriptorSetWithTemplateKHR) X(vkCmdPushDescriptorSetKHR) X(vkGetDeviceBufferMemoryRequirements)
#define VK_SHADER_OBJECT_FUNCTIONS(X) X(vkCreateShadersEXT) X(vkDestroyShaderEXT) X(vkCmdBindShadersEXT) X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) \
   X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetPolygonModeEXT) X(vkCmdSetRasterizationSamplesEXT) X(vkCmdSetSampleMaskEXT) X(vkCmdSetAlphaToCoverageEnableEXT) \
   X(vkCmdSetPrimitiveTopology) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetCullMode) \
   X(vkCmdSetFrontFace) X(vkCmdSetDepthBiasEnable) X(vkCmdSetColorBlendEnableEXT) X(vkCmdSetColorWriteMaskEXT) X(vkCmdSetPatchControlPointsEXT) \
   X(vkCmdSetTessellationDomainOriginEXT)
#define VK_VERTEX_INPUT_FUNCTIONS(X) X(vkCmdSetVertexInputEXT)
#define VK_MESH_FUNCTIONS(X) X(vkCmdDrawMeshTasksEXT)
// clang-format on
VK_TRACKING_FUNCTIONS(DECLARE)
VK_SHADER_OBJECT_FUNCTIONS(DECLARE)
VK_VERTEX_INPUT_FUNCTIONS(DECLARE)
VK_MESH_FUNCTIONS(DECLARE)

constexpr uint32_t TARGET_SIZE = 16;
constexpr VkFormat FORMAT = VK_FORMAT_R32_SFLOAT;
constexpr VkFormat FORMATS[] = {FORMAT, FORMAT};
constexpr VkImageUsageFlags TARGET_USAGE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
constexpr VkImageLayout TARGET_LAYOUT = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr VkRect2D AREA = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}};

template <typename Function>
Function Get(HMODULE module, const char* name)
{
   const auto function = reinterpret_cast<Function>(GetProcAddress(module, name));
   if (!function)
      Fail(name, 0);
   return function;
}

void Expect(const std::string& what, const auto& found, const auto& wanted)
{
   Report(found == wanted, what, found == wanted ? "" : std::to_string(found) + " instead of " + std::to_string(wanted));
}

struct Target
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

Target CreateTarget(uint32_t layers = 1, VkImageUsageFlags usage = TARGET_USAGE, VkFormat format = FORMAT, uint32_t size = TARGET_SIZE)
{
   VkImageCreateInfo info = GetImageInfo(size, size, format, usage);
   info.arrayLayers = layers;
   const VkImage image = CreateBoundImage(info);
   const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image,
      .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
   return {image, CREATE(ImageView, view)};
}

struct Test
{
   void Run(const std::function<void(VkCommandBuffer)>& record)
   {
      const VkCommandBuffer commands = AllocateCommands(pool);
      Begin(commands);
      record(commands);
      const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
      End(commands);
      Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
      WaitAndReset(fence);
      set_step(TrackingStep::None);
   }

   // The targets' contents before it are gone
   void BeginPass(VkCommandBuffer commands, std::span<const Target> to, uint32_t layers = 1, uint32_t size = TARGET_SIZE) const
   {
      std::vector<VkRenderingAttachmentInfo> attachments;
      for (const Target& attached : to)
      {
         const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = TARGET_LAYOUT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = attached.image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
         vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
         attachments.push_back({.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = attached.view,
            .imageLayout = TARGET_LAYOUT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE});
      }
      const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .renderArea = {{0, 0}, {size, size}},
         .layerCount = layers,
         .colorAttachmentCount = uint32_t(attachments.size()),
         .pColorAttachments = attachments.data()};
      vkCmdBeginRendering(commands, &rendering);
      if (size == TARGET_SIZE)
         SetRects(commands);
   }

   void SetRects(VkCommandBuffer commands) const
   {
      constexpr VkViewport VIEWPORT = {.width = TARGET_SIZE, .height = TARGET_SIZE, .maxDepth = 1.f};
      vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
      vkCmdSetScissor(commands, 0, 1, &AREA);
   }

   // What Luma recorded at it
   TrackingResult Draw(VkCommandBuffer commands, TrackingStep step) const
   {
      get_result();
      set_step(step);
      vkCmdDraw(commands, 3, 1, 0, 0);
      set_step(TrackingStep::None);
      return get_result();
   }

   TrackingResult DrawAlone(VkCommandBuffer commands, TrackingStep step) const
   {
      BeginPass(commands, {&target, 1});
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, triangle);
      const TrackingResult found = Draw(commands, step);
      vkCmdEndRendering(commands);
      return found;
   }

   TrackingResult Dispatch(VkCommandBuffer commands, TrackingStep step) const
   {
      get_result();
      set_step(step);
      vkCmdDispatch(commands, 1, 1, 1);
      set_step(TrackingStep::None);
      return get_result();
   }

   void Copy(VkCommandBuffer commands, const Target& from, VkDeviceSize offset = 0) const
   {
      Transition(commands, from.image, TARGET_LAYOUT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      CopyToBuffer(commands, from.image, TARGET_SIZE, TARGET_SIZE, result, offset);
   }

   template <typename Value>
   Value Read(VkDeviceSize offset = 0) const
   {
      Value value = {};
      memcpy(&value, result.data + offset, sizeof(value));
      return value;
   }

   std::function<void()> present; // A frame of the app's
   void (*set_step)(TrackingStep) = nullptr;
   TrackingResult (*get_result)() = nullptr;
   VkQueue queue = VK_NULL_HANDLE;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   Buffer result;
   Target target, second_target;
   VkPipelineLayout empty_layout = VK_NULL_HANDLE;
   VkPipeline triangle = VK_NULL_HANDLE; // To one target
   VkPipelineLayout layout = VK_NULL_HANDLE, other_layout = VK_NULL_HANDLE; // Incompatible from the first set on
   VkDescriptorSet set = VK_NULL_HANDLE, other_set = VK_NULL_HANDLE;
};

void ExpectPasses(const std::string& what, const TrackingResult& found, uint32_t draws, uint32_t dispatches)
{
   const bool passed = found.calls == 1 && found.draws == draws && found.dispatches == dispatches;
   Report(passed, what, passed ? "" : std::to_string(found.calls) + " calls, " + std::to_string(found.draws) + " draws and " + std::to_string(found.dispatches) + " dispatches of Luma's");
}

VkPipelineRenderingCreateInfo GetRendering(uint32_t targets)
{
   return {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = targets, .pColorAttachmentFormats = FORMATS};
}

// The stride of the last bind that had one, with the buffer of the last bind
void TestStrides(Test& test)
{
   constexpr VkVertexInputBindingDescription BINDING = {0, 0, VK_VERTEX_INPUT_RATE_VERTEX};
   constexpr VkVertexInputAttributeDescription ATTRIBUTE = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
   constexpr VkDynamicState DYNAMIC[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("PositionVS"), "PositionVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TargetPS"), "TargetPS"));
   const VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   state.info.pNext = &rendering;
   state.vertex_input.vertexBindingDescriptionCount = state.vertex_input.vertexAttributeDescriptionCount = 1;
   state.vertex_input.pVertexBindingDescriptions = &BINDING;
   state.vertex_input.pVertexAttributeDescriptions = &ATTRIBUTE;
   state.dynamic.dynamicStateCount = uint32_t(std::size(DYNAMIC));
   state.dynamic.pDynamicStates = DYNAMIC;
   const VkPipeline pipeline = state.Create();
   constexpr std::array<std::array<float, 4>, 3> POSITIONS = {{{-1.f, -1.f}, {3.f, -1.f}, {-1.f, 3.f}}};
   constexpr VkDeviceSize OFFSET = 0, STRIDE = sizeof(POSITIONS[0]);
   const Buffer nothing = CreateBuffer(sizeof(POSITIONS), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), positions = CreateBuffer(sizeof(POSITIONS), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   memset(nothing.data, 0, sizeof(POSITIONS));
   memcpy(positions.data, POSITIONS.data(), sizeof(POSITIONS));
   test.Run([&](VkCommandBuffer commands) {
      test.BeginPass(commands, {&test.target, 1});
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      vkCmdBindVertexBuffers2(commands, 0, 1, &nothing.buffer, &OFFSET, nullptr, &STRIDE);
      vkCmdBindVertexBuffers(commands, 0, 1, &positions.buffer, &OFFSET);
      ExpectPasses("passes before a draw with a dynamic stride", test.Draw(commands, TrackingStep::Passes), 1, 1);
      vkCmdEndRendering(commands);
      test.Copy(commands, test.target);
   });
   Expect("the draw has its last vertex buffer", test.Read<float>(), 0.5f);
}

// The same with the vertex input set by a command
void TestVertexInput(Test& test)
{
   constexpr VkDynamicState DYNAMIC[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("PositionVS"), "PositionVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TargetPS"), "TargetPS"));
   const VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   state.info.pNext = &rendering;
   state.info.pVertexInputState = nullptr;
   state.dynamic.dynamicStateCount = uint32_t(std::size(DYNAMIC));
   state.dynamic.pDynamicStates = DYNAMIC;
   const VkPipeline pipeline = state.Create();
   // The positions are the last two of the four
   constexpr std::array<std::array<float, 4>, 3> VERTICES = {{{0.f, 0.f, -1.f, -1.f}, {0.f, 0.f, 3.f, -1.f}, {0.f, 0.f, -1.f, 3.f}}};
   constexpr VkVertexInputBindingDescription2EXT BINDING = {
      .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, .stride = sizeof(VERTICES[0]), .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1};
   constexpr VkVertexInputAttributeDescription2EXT ATTRIBUTE = {
      .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 2 * sizeof(float)};
   constexpr VkDeviceSize OFFSET = 0;
   const Buffer vertices = CreateBuffer(sizeof(VERTICES), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   memcpy(vertices.data, VERTICES.data(), sizeof(VERTICES));
   test.Run([&](VkCommandBuffer commands) {
      test.BeginPass(commands, {&test.target, 1});
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      vkCmdBindVertexBuffers(commands, 0, 1, &vertices.buffer, &OFFSET);
      test.get_result();
      vkCmdSetVertexInputEXT(commands, 1, &BINDING, 1, &ATTRIBUTE);
      Expect("a vertex input is told", test.get_result().vertex_inputs, 1u);
      const TrackingResult found = test.Draw(commands, TrackingStep::Passes);
      ExpectPasses("passes before a draw with a dynamic vertex input", found, 1, 1);
      Expect("the draw's attributes are known", found.attributes, 1u);
      vkCmdEndRendering(commands);
      test.Copy(commands, test.target);
   });
   Expect("the draw has its vertex input", test.Read<float>(), 0.5f);
}

// Luma's passes would depend on the game's condition, or count in its queries
void TestScopes(Test& test, VkPipeline compute)
{
   const Buffer condition = CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT);
   memset(condition.data, 0xFF, sizeof(uint32_t));
   const VkConditionalRenderingBeginInfoEXT conditional = {.sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = condition.buffer};
   constexpr VkQueryPoolCreateInfo POOL = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
   const VkQueryPool queries = CREATE(QueryPool, POOL);
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TrackingFeedback"), "main"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TargetPS"), "TargetPS"));
   const VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   state.info.pNext = &rendering;
   const VkPipeline feedback = state.Create();
   test.Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.other_layout, 0, 1, &test.other_set, 0, nullptr);

      test.BeginPass(commands, {&test.target, 1});
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.triangle);
      vkCmdBeginConditionalRenderingEXT(commands, &conditional);
      ExpectPasses("no pass in conditional rendering that began in the game's", test.Draw(commands, TrackingStep::Passes), 0, 0);
      vkCmdEndConditionalRenderingEXT(commands);
      ExpectPasses("passes after it", test.Draw(commands, TrackingStep::Passes), 1, 1);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, feedback);
      vkCmdBeginTransformFeedbackEXT(commands, 0, 0, nullptr, nullptr);
      ExpectPasses("no pass in transform feedback", test.Draw(commands, TrackingStep::Skipped), 0, 0);
      vkCmdEndTransformFeedbackEXT(commands, 0, 0, nullptr, nullptr);
      ExpectPasses("passes after it", test.Draw(commands, TrackingStep::Passes), 1, 1);
      vkCmdEndRendering(commands);

      vkCmdBeginConditionalRenderingEXT(commands, &conditional);
      ExpectPasses("no pass in conditional rendering outside of the game's", test.DrawAlone(commands, TrackingStep::Passes), 0, 0);
      ExpectPasses("nor before a dispatch", test.Dispatch(commands, TrackingStep::Passes), 0, 0);
      vkCmdEndConditionalRenderingEXT(commands);
      ExpectPasses("passes after it", test.DrawAlone(commands, TrackingStep::Passes), 1, 1);

      vkCmdResetQueryPool(commands, queries, 0, 1);
      vkCmdBeginQuery(commands, queries, 0, VK_QUERY_CONTROL_PRECISE_BIT);
      ExpectPasses("only the pass without draws in a query around the game's", test.DrawAlone(commands, TrackingStep::Passes), 0, 1);
      vkCmdEndQuery(commands, queries, 0);
      ExpectPasses("passes after it", test.DrawAlone(commands, TrackingStep::Passes), 1, 1);
   });
   uint32_t samples = 0;
   Check(vkGetQueryPoolResults(device, queries, 0, 1, sizeof(samples), &samples, sizeof(samples), VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
   Expect("the query counts the game's draw alone", samples, TARGET_SIZE * TARGET_SIZE);
}

// The game goes on with a command of its pass that isn't a draw
void TestEvent(Test& test)
{
   const Buffer indices = CreateBuffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   TrackingResult found;
   test.Run([&](VkCommandBuffer commands) {
      test.BeginPass(commands, {&test.target, 1});
      test.get_result();
      test.set_step(TrackingStep::Event);
      vkCmdBindIndexBuffer(commands, indices.buffer, 0, VK_INDEX_TYPE_UINT16);
      found = test.get_result();
      constexpr VkClearAttachment CLEAR = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .clearValue = {.color = {{0.625f}}}};
      constexpr VkClearRect RECT = {AREA, 0, 1};
      vkCmdClearAttachments(commands, 1, &CLEAR, 1, &RECT);
      vkCmdEndRendering(commands);
      test.Copy(commands, test.target);
   });
   Expect("a pass at an event in the game's", found.dispatches, 1u);
   Expect("the game's clear after it", test.Read<float>(), 0.625f);
}

// Commands of extensions the device may not have
void TestCommands(Test& test, HMODULE luma, VkPipeline compute)
{
   const Buffer indices = CreateBuffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   std::string failed;
   test.Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.other_layout, 0, 1, &test.other_set, 0, nullptr);
      failed = Get<const char* (*)(VkCommandBuffer, VkBuffer)>(luma, "LumaTrackingCheckCommands")(commands, indices.buffer);
   });
   Report(failed.empty(), "a dispatch with first groups, ray tracing after a pass and a depth bias in another format", failed);
}

// The last subpass reads what the first one draws to: that's how a pass of Luma's finds it once it left the game's
void TestSubpasses(Test& test)
{
   constexpr VkAttachmentReference WRITTEN = {0, TARGET_LAYOUT}, READ = {0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   const VkSubpassDescription subpasses[] = {{.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &WRITTEN},
      {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .inputAttachmentCount = 1, .pInputAttachments = &READ}};
   constexpr VkAttachmentDescription ATTACHMENT = {.format = FORMAT,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
   constexpr VkSubpassDependency DEPENDENCY = {.srcSubpass = 0,
      .dstSubpass = 1,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &ATTACHMENT,
      .subpassCount = 2,
      .pSubpasses = subpasses,
      .dependencyCount = 1,
      .pDependencies = &DEPENDENCY};
   const VkRenderPass pass = CREATE(RenderPass, info);
   const Target target = CreateTarget(1, TARGET_USAGE | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, TARGET_SIZE, TARGET_SIZE, {&target.view, 1});
   GraphicsPipelineState state(test.empty_layout, pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TargetPS"), "TargetPS"));
   const VkPipeline pipeline = state.Create();
   test.Run([&](VkCommandBuffer commands) {
      constexpr VkClearValue CLEAR = {};
      const VkRenderPassBeginInfo begin = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = framebuffer, .renderArea = AREA, .clearValueCount = 1, .pClearValues = &CLEAR};
      vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
      test.SetRects(commands);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      ExpectPasses("a pass that reads the target of the first of two subpasses", test.Draw(commands, TrackingStep::Target), 0, 1);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdEndRenderPass(commands);
      CopyToBuffer(commands, target.image, TARGET_SIZE, TARGET_SIZE, test.result);
   });
   Expect("the game's draw after it", test.Read<float>(), 0.5f);
}

void TestLayers(Test& test)
{
   const Target layers = CreateTarget(2);
   test.Run([&](VkCommandBuffer commands) {
      test.BeginPass(commands, {&layers, 1}, 2);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.triangle);
      ExpectPasses("a pass that reads a target's layers and one of them again", test.Draw(commands, TrackingStep::Layers), 0, 1);
      vkCmdEndRendering(commands);
      test.Copy(commands, layers);
   });
   Expect("the game's draw to them after it", test.Read<float>(), 0.5f);
}

// Outputs that go to other attachments than their own
void TestLocations(Test& test)
{
   constexpr uint32_t LOCATIONS[] = {1, 0}, INDICES[] = {1, 0};
   const VkRenderingInputAttachmentIndexInfoKHR inputs = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR, .colorAttachmentCount = 2, .pColorAttachmentInputIndices = INDICES};
   const VkRenderingAttachmentLocationInfoKHR locations = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR, .colorAttachmentCount = 2, .pColorAttachmentLocations = LOCATIONS};
   VkRenderingInputAttachmentIndexInfoKHR chained_inputs = inputs;
   VkRenderingAttachmentLocationInfoKHR chained = locations;
   chained.pNext = &chained_inputs;
   VkPipelineRenderingCreateInfo rendering = GetRendering(2);
   rendering.pNext = &chained;
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TwoTargetsPS"), "TwoTargetsPS"));
   state.info.pNext = &rendering;
   state.blend.attachmentCount = 2;
   const VkPipeline pipeline = state.Create();
   const Target targets[] = {test.target, test.second_target};
   test.Run([&](VkCommandBuffer commands) {
      test.BeginPass(commands, targets);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      vkCmdSetRenderingAttachmentLocationsKHR(commands, &locations);
      vkCmdSetRenderingInputAttachmentIndicesKHR(commands, &inputs);
      ExpectPasses("passes in one whose outputs go to other attachments", test.Draw(commands, TrackingStep::Passes), 1, 1);
      vkCmdEndRendering(commands);
      test.Copy(commands, targets[0]);
      test.Copy(commands, targets[1], TARGET_SIZE * TARGET_SIZE * sizeof(float));
   });
   Expect("the first attachment has the second output", test.Read<float>(), 0.75f);
   Expect("the second one the first", test.Read<float>(TARGET_SIZE * TARGET_SIZE * sizeof(float)), 0.25f);
}

// The sets of the next pipeline are bound while a replaced one still is, and a pass of Luma's comes between
void TestSets(Test& test, VkPipeline next)
{
   const VkPipeline replaced = CreateComputePipeline(test.layout, LoadShader("ReplacedCS"), "ReplacedCS");
   test.Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, replaced);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.other_layout, 0, 1, &test.other_set, 0, nullptr);
      ExpectPasses("a pass after sets bound ahead of their pipeline", test.DrawAlone(commands, TrackingStep::Dispatch), 0, 1);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, next);
      vkCmdDispatch(commands, 1, 1, 1);
   });
   Expect("the pipeline has them", test.Read<uint32_t>(), 3u);
   test.Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, replaced);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &test.set, 0, nullptr);
      ExpectPasses("a pass before a replaced shader's dispatch", test.Dispatch(commands, TrackingStep::Dispatch), 0, 1);
   });
   Expect("the replaced shader has Luma's cbuffers", test.Read<uint32_t>(), 2u);
}

void WaitForShaders(VkCommandBuffer commands)
{
   constexpr VkMemoryBarrier BARRIER = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
}

// The game's shaders in place of the replaced ones, which write 2, from an event on
void TestOriginal(Test& test)
{
   const VkPipeline compute = CreateComputePipeline(test.layout, LoadShader("ReplacedCS"), "ReplacedCS");
   const auto dispatch = [&](TrackingStep step, uint32_t passes, const std::function<void(VkCommandBuffer)>& then = {}) {
      test.Run([&](VkCommandBuffer commands) {
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &test.set, 0, nullptr);
         ExpectPasses("a dispatch of a replaced shader", test.Dispatch(commands, step), 0, passes);
         if (!then)
            return;
         WaitForShaders(commands);
         then(commands);
      });
      return test.Read<uint32_t>();
   };
   Expect("a dispatch with the replaced shader", dispatch(TrackingStep::None, 0), 2u);
   Expect("one with the game's", dispatch(TrackingStep::Original, 0), 1u);
   Expect("the same between passes of Luma's", dispatch(TrackingStep::OriginalPasses, 2), 1u);
   Expect("the next one of the pipeline", dispatch(TrackingStep::Original, 0, [&](VkCommandBuffer commands) { test.Dispatch(commands, TrackingStep::None); }), 1u);
   Expect("one after the pipeline is bound again", dispatch(TrackingStep::Original, 0, [&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      test.Dispatch(commands, TrackingStep::None);
   }),
      2u);

   constexpr VkFormat UINT_FORMAT = VK_FORMAT_R32_UINT;
   const Target target = CreateTarget(1, TARGET_USAGE, UINT_FORMAT);
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("LibraryPS"), "LibraryPS"));
   VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   rendering.pColorAttachmentFormats = &UINT_FORMAT;
   state.info.pNext = &rendering;
   const VkPipeline pipeline = state.Create();
   const auto draw = [&](TrackingStep step, uint32_t passes) {
      test.Run([&](VkCommandBuffer commands) {
         test.BeginPass(commands, {&target, 1});
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         ExpectPasses("a draw of a replaced shader", test.Draw(commands, step), 0, passes);
         vkCmdEndRendering(commands);
         test.Copy(commands, target);
      });
      return test.Read<uint32_t>();
   };
   Expect("a draw with the replaced shader", draw(TrackingStep::None, 0), 2u);
   Expect("one with the game's", draw(TrackingStep::Original, 0), 4u);
   Expect("the same between passes of Luma's", draw(TrackingStep::OriginalPasses, 2), 4u);
}

// The viewport loses its right half, the scissor its lower one, and the pass is cleared to 0.875 instead of 0
void TestEdits(Test& test)
{
   const auto expect = [&](const std::string& what) {
      constexpr VkDeviceSize RIGHT = (TARGET_SIZE - 1) * sizeof(float), BELOW = VkDeviceSize(TARGET_SIZE - 1) * TARGET_SIZE * sizeof(float);
      Expect(what, test.Read<float>(), 0.5f);
      Expect(what + ": outside of the viewport", test.Read<float>(RIGHT), 0.875f);
      Expect(what + ": outside of the scissor", test.Read<float>(BELOW), 0.875f);
   };
   for (const TrackingStep step : {TrackingStep::None, TrackingStep::Dispatch})
   {
      test.Run([&](VkCommandBuffer commands) {
         test.set_step(TrackingStep::Edit);
         test.BeginPass(commands, {&test.target, 1});
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.triangle);
         test.Draw(commands, step);
         vkCmdEndRendering(commands);
         test.Copy(commands, test.target);
      });
      expect(step == TrackingStep::None ? "a draw in an edited pass" : "one after a pass of Luma's");
   }

   constexpr VkAttachmentDescription ATTACHMENT = {.format = FORMAT,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
   constexpr VkAttachmentReference WRITTEN = {0, TARGET_LAYOUT};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &WRITTEN};
   const VkRenderPassCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ATTACHMENT, .subpassCount = 1, .pSubpasses = &subpass};
   const VkRenderPass pass = CREATE(RenderPass, info);
   const Target target = CreateTarget();
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, TARGET_SIZE, TARGET_SIZE, {&target.view, 1});
   test.Run([&](VkCommandBuffer commands) {
      constexpr VkClearValue CLEAR = {};
      const VkRenderPassBeginInfo begin = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = framebuffer, .renderArea = AREA, .clearValueCount = 1, .pClearValues = &CLEAR};
      test.set_step(TrackingStep::Edit);
      vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
      test.set_step(TrackingStep::None);
      vkCmdEndRenderPass(commands);
      CopyToBuffer(commands, target.image, TARGET_SIZE, TARGET_SIZE, test.result);
   });
   Expect("the edited clear of a render pass", test.Read<float>(), 0.875f);

   test.get_result();
   test.Run([&](VkCommandBuffer) { test.set_step(TrackingStep::End); });
   Expect("a pass at the end of the recording", test.get_result().dispatches, 1u);
}

// What is told of the shaders and pipelines, and those an event changed
void TestObjects(Test& test, HMODULE luma)
{
   const auto has_pipeline = Get<bool (*)(VkPipeline, const char*, const char*, const char*)>(luma, "LumaTrackingHasPipeline");
   const auto count_shaders = Get<int (*)(const char*)>(luma, "LumaTrackingShaders");
   count_shaders("TriangleVS");
   count_shaders("TargetPS");
   count_shaders("PlainCS");
   const VkPipeline compute = CreateComputePipeline(test.layout, LoadShader("PlainCS"), "PlainCS");
   Report(has_pipeline(compute, nullptr, nullptr, "PlainCS"), "a compute pipeline is told with its shader");
   Expect("its module is told once", count_shaders("PlainCS"), 1);

   const VkShaderModule vertex = LoadShader("TriangleVS"), pixel = LoadShader("TargetPS");
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "TriangleVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, pixel, "TargetPS"));
   const VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   state.info.pNext = &rendering;
   const auto create = [&] {
      VkPipeline pipeline = VK_NULL_HANDLE;
      Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &state.info, nullptr, &pipeline), "vkCreateGraphicsPipelines");
      return pipeline;
   };
   const VkPipeline plain = create();
   Report(has_pipeline(plain, "TriangleVS", "TargetPS", nullptr), "a graphics pipeline is told with its shaders");
   Expect("its modules are told once", count_shaders("TriangleVS") + count_shaders("TargetPS"), 2);
   vkDestroyPipeline(device, plain, nullptr);
   Report(!has_pipeline(plain, "TriangleVS", "TargetPS", nullptr), "its end is told");

   const std::vector<char> code = ReadShader("TargetPS");
   const VkShaderModuleCreateInfo inline_code = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
   state.stages[1].module = VK_NULL_HANDLE;
   state.stages[1].pNext = &inline_code;
   const VkPipeline with_code = create();
   Report(has_pipeline(with_code, "TriangleVS", "TargetPS", nullptr), "a pipeline with a shader's code is told with its shaders");
   Expect("the code is told", count_shaders("TargetPS"), 1);
   vkDestroyPipeline(device, with_code, nullptr);
   state.stages[1] = GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, pixel, "TargetPS");

   const auto create_part = [&](VkGraphicsPipelineLibraryFlagsEXT subsets, std::span<const VkPipeline> libraries, uint32_t first_stage, uint32_t stage_count) {
      VkPipelineRenderingCreateInfo part_rendering = rendering; // The validation layer writes to a library's
      const VkPipelineLibraryCreateInfoKHR linked = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .pNext = &part_rendering, .libraryCount = uint32_t(libraries.size()), .pLibraries = libraries.data()};
      const VkGraphicsPipelineLibraryCreateInfoEXT library = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = &linked, .flags = subsets};
      VkGraphicsPipelineCreateInfo info = state.info;
      info.pNext = subsets ? static_cast<const void*>(&library) : &linked;
      info.flags = subsets ? VK_PIPELINE_CREATE_LIBRARY_BIT_KHR : 0u;
      info.stageCount = stage_count;
      info.pStages = state.stages + first_stage;
      VkPipeline pipeline = VK_NULL_HANDLE;
      Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "a pipeline library");
      cleanup.push_back([pipeline] { vkDestroyPipeline(device, pipeline, nullptr); });
      return pipeline;
   };
   const VkPipeline libraries[] = {create_part(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, {}, 0, 1),
      create_part(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, {}, 1, 1)};
   Report(has_pipeline(libraries[0], "TriangleVS", nullptr, nullptr) && has_pipeline(libraries[1], nullptr, "TargetPS", nullptr), "pipeline libraries are told with their shaders");
   Report(has_pipeline(create_part(0, libraries, 0, 0), "TriangleVS", "TargetPS", nullptr), "the pipeline linked from them with both");

   const auto draw = [&](VkPipeline pipeline) {
      test.Run([&](VkCommandBuffer commands) {
         test.BeginPass(commands, {&test.target, 1});
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         test.Draw(commands, TrackingStep::None);
         vkCmdEndRendering(commands);
         test.Copy(commands, test.target);
      });
      vkDestroyPipeline(device, pipeline, nullptr);
      return test.Read<float>();
   };
   test.set_step(TrackingStep::Edit);
   const VkGraphicsPipelineCreateInfo infos[] = {state.info, state.info};
   VkPipeline edited[2] = {};
   Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 2, infos, nullptr, edited), "two pipelines");
   test.set_step(TrackingStep::None);
   Expect("a pipeline that an event made write nothing", draw(edited[0]), 0.f);
   Expect("the other one of the same call", draw(edited[1]), 0.5f);
   const auto refuse = Get<void (*)(bool)>(luma, "LumaTrackingRefuse");
   refuse(true);
   test.set_step(TrackingStep::Refused);
   const VkPipeline refused = create();
   refuse(false);
   Report(has_pipeline(refused, "TriangleVS", "TargetPS", nullptr), "the game's own is told when the driver refuses the changed one");
   Expect("it draws", draw(refused), 0.5f);
}

// An event makes the game's buffers larger, and draws its pass to another view
void TestResources(Test& test, HMODULE luma)
{
   static constexpr VkBufferCreateInfo INFO = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1000, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
   constexpr VkDeviceBufferMemoryRequirements QUESTION = {.sType = VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS, .pCreateInfo = &INFO};
   const auto refuse = Get<void (*)(bool)>(luma, "LumaTrackingRefuse");
   for (const auto& [step, larger, what] : {std::tuple(TrackingStep::None, false, "a buffer"), std::tuple(TrackingStep::Edit, true, "one that an event made larger"),
           std::tuple(TrackingStep::Refused, false, "one the driver only takes as the game's")})
   {
      if (step == TrackingStep::Refused)
         refuse(true);
      test.set_step(step);
      const VkBuffer buffer = CREATE(Buffer, INFO);
      VkMemoryRequirements2 asked = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
      vkGetDeviceBufferMemoryRequirements(device, &QUESTION, &asked);
      test.set_step(TrackingStep::None);
      if (step == TrackingStep::Refused)
         refuse(false);
      VkMemoryRequirements made = {};
      vkGetBufferMemoryRequirements(device, buffer, &made);
      Expect(what, made.size >= 1 << 20, larger);
      if (step != TrackingStep::Refused)
         Expect(std::string(what) + ": its size before it's made", asked.memoryRequirements.size, made.size);
   }

   Get<void (*)(VkImageView)>(luma, "LumaTrackingView")(test.second_target.view);
   for (const TrackingStep step : {TrackingStep::None, TrackingStep::Passes})
   {
      TrackingResult found;
      test.Run([&](VkCommandBuffer commands) {
         test.BeginPass(commands, {&test.second_target, 1}); // Clears it
         vkCmdEndRendering(commands);
         test.set_step(TrackingStep::View);
         test.BeginPass(commands, {&test.target, 1});
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.triangle);
         found = test.Draw(commands, step);
         vkCmdEndRendering(commands);
         test.Copy(commands, test.second_target);
      });
      const std::string what = step == TrackingStep::None ? "a pass to another view than the game's" : "the same after passes of Luma's";
      Expect(what, test.Read<float>(), 0.5f);
      Report(found.target == test.second_target.image, what + ": its image is the bound target");
   }
}

// Luma is off, and what is told at the begin of a recording
void TestSwitches(Test& test, HMODULE luma)
{
   const auto enable = Get<void (*)(bool)>(luma, "LumaTrackingEnable");
   enable(false);
   TrackingResult found;
   test.Run([&](VkCommandBuffer commands) { found = test.DrawAlone(commands, TrackingStep::Passes); });
   Report(found.calls == 0 && found.off_calls == 1, "a draw while Luma is off is told as that", std::to_string(found.calls) + " calls and " + std::to_string(found.off_calls) + " while off");
   enable(true);
   test.Run([&](VkCommandBuffer commands) { found = test.DrawAlone(commands, TrackingStep::None); });
   Report(found.calls == 1 && found.off_calls == 0, "one after it's on again isn't", std::to_string(found.calls) + " calls and " + std::to_string(found.off_calls) + " while off");

   test.get_result();
   test.set_step(TrackingStep::Begin);
   test.Run([&](VkCommandBuffer commands) {
      found = test.get_result();
      test.set_step(TrackingStep::None);
      test.DrawAlone(commands, TrackingStep::None);
      test.Copy(commands, test.target);
   });
   Expect("the begin of a recording is told", found.recordings, 1u);
   Expect("a pass at it", found.dispatches, 1u);
   Expect("the game's draw after it", test.Read<float>(), 0.5f);
}

// The game's call with some of its descriptors and constants replaced, and the next one with its own again
void TestOverrides(Test& test, bool pushes)
{
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   constexpr VkDescriptorSetLayoutBinding RESULT = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
   const VkDescriptorSetLayout set_layouts[] = {CreateSetLayout({&RESULT, 1}), CreateSetLayout(BINDINGS, pushes ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0)};
   constexpr std::array<float, 2> FACTORS = {0.f, 1.f};
   const VkPipelineLayout layout = CreatePipelineLayout(set_layouts, {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FACTORS)});
   const VkPipeline pipeline = CreateComputePipeline(layout, LoadShader("OverriddenCS"), "OverriddenCS");
   constexpr VkSamplerCreateInfo SAMPLER = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   const VkDescriptorImageInfo sampler = {.sampler = CREATE(Sampler, SAMPLER)}; // Point
   constexpr VkClearColorValue GRAY = {{0.5f}}, BLACK = {};
   constexpr VkImageSubresourceRange RANGE = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
   const VkImage image = CreateBoundImage(GetImageInfo(2, 1, FORMAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
   const VkImage stored = CreateBoundImage(GetImageInfo(2, 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
   const VkDescriptorImageInfo storage = {.imageView = CreateView(stored, VK_FORMAT_R16G16B16A16_SFLOAT), .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
   VkDescriptorImageInfo images[2];
   std::ranges::fill(images, VkDescriptorImageInfo{.imageView = CreateView(image, FORMAT), .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
   const VkDescriptorSet set = pushes ? VK_NULL_HANDLE : AllocateSet(CreateSetPool(1, SIZES), set_layouts[1]);
   const VkWriteDescriptorSet writes[] = {
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 2, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = images},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &sampler},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &storage}};
   if (!pushes)
      vkUpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);
   const std::string kind = pushes ? " (pushed descriptors)" : "";
   const auto expect = [&](const std::string& what, TrackingStep step, bool once_more, float wanted) {
      TrackingResult found;
      test.Run([&](VkCommandBuffer commands) {
         Transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &GRAY, 1, &RANGE);
         Transition(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
         Transition(commands, stored, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         vkCmdClearColorImage(commands, stored, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &BLACK, 1, &RANGE);
         Transition(commands, stored, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &test.set, 0, nullptr);
         if (pushes)
            vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1, uint32_t(std::size(writes)), writes);
         else
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 1, 1, &set, 0, nullptr);
         vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FACTORS), FACTORS.data());
         found = test.Dispatch(commands, step);
         if (!once_more)
            return;
         WaitForShaders(commands);
         test.Dispatch(commands, TrackingStep::None);
      });
      const float value = test.Read<float>();
      Report(std::abs(value - wanted) < 0.02f, what + kind, std::to_string(value) + " instead of " + std::to_string(wanted));
      return found;
   };
   expect("a dispatch with the game's image, sampler and constant", TrackingStep::None, false, 0.5f);
   expect("one with another image and the game's sampler", TrackingStep::Images, false, 0.f);
   Expect("replacing what the game hasn't is refused" + kind, expect("one with all four replaced", TrackingStep::Overrides, false, 2.2f).refusals, 5u);
   expect("the next one with the game's", TrackingStep::Overrides, true, 0.5f);
}

// The game's shader in place of the replaced one, in a target that is upgraded
void TestUpgradedOriginal(Test& test)
{
   constexpr VkFormat UPGRADED = VK_FORMAT_R8G8B8A8_UNORM;
   const Target target = CreateTarget(1, TARGET_USAGE, UPGRADED), floats = CreateTarget(1, TARGET_USAGE | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("BrightPS"), "BrightPS"));
   VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   rendering.pColorAttachmentFormats = &UPGRADED;
   state.info.pNext = &rendering;
   const VkPipeline pipeline = state.Create();
   for (const auto& [step, draws, dispatches, wanted, what] :
      {std::tuple(TrackingStep::None, 0u, 0u, 2.f, "a replaced shader in an upgraded target"), std::tuple(TrackingStep::Original, 0u, 0u, 3.f, "the game's there"),
         std::tuple(TrackingStep::OriginalPasses, 0u, 2u, 3.f, "the same between passes of Luma's")})
   {
      test.Run([&](VkCommandBuffer commands) {
         test.BeginPass(commands, {&target, 1});
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         ExpectPasses(what, test.Draw(commands, step), draws, dispatches);
         vkCmdEndRendering(commands);
         // To floats, as the game would copy its 8 bits
         Transition(commands, target.image, TARGET_LAYOUT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         Transition(commands, floats.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         constexpr VkImageSubresourceLayers LAYERS = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
         constexpr VkOffset3D END = {TARGET_SIZE, TARGET_SIZE, 1};
         constexpr VkImageBlit BLIT = {.srcSubresource = LAYERS, .srcOffsets = {{}, END}, .dstSubresource = LAYERS, .dstOffsets = {{}, END}};
         vkCmdBlitImage(commands, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, floats.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &BLIT, VK_FILTER_NEAREST);
         Transition(commands, floats.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, TARGET_LAYOUT);
         test.Copy(commands, floats);
      });
      Expect(what, test.Read<float>(), wanted);
   }
}

// The states below that a pipeline can have dynamic without VK_EXT_extended_dynamic_state3
constexpr VkDynamicState COMMON_STATES[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT,
   VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
   VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};

void SetCommonState(VkCommandBuffer commands, uint32_t size = TARGET_SIZE)
{
   const VkViewport viewport = {.width = float(size), .height = float(size), .maxDepth = 1.f};
   const VkRect2D area = {{0, 0}, {size, size}};
   vkCmdSetViewportWithCount(commands, 1, &viewport);
   vkCmdSetScissorWithCount(commands, 1, &area);
   vkCmdSetRasterizerDiscardEnable(commands, VK_FALSE);
   vkCmdSetVertexInputEXT(commands, 0, nullptr, 0, nullptr);
   vkCmdSetPrimitiveTopology(commands, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   vkCmdSetPrimitiveRestartEnable(commands, VK_FALSE);
   vkCmdSetDepthTestEnable(commands, VK_FALSE);
   vkCmdSetDepthWriteEnable(commands, VK_FALSE);
   vkCmdSetStencilTestEnable(commands, VK_FALSE);
   vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
   vkCmdSetFrontFace(commands, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   vkCmdSetDepthBiasEnable(commands, VK_FALSE);
}

// Every state that a draw with shader objects takes from commands
void SetObjectState(VkCommandBuffer commands, uint32_t size = TARGET_SIZE)
{
   constexpr VkSampleMask SAMPLES = ~0u;
   constexpr VkBool32 NO_BLEND = VK_FALSE;
   constexpr VkColorComponentFlags WRITES = 0xF;
   SetCommonState(commands, size);
   vkCmdSetPolygonModeEXT(commands, VK_POLYGON_MODE_FILL);
   vkCmdSetRasterizationSamplesEXT(commands, VK_SAMPLE_COUNT_1_BIT);
   vkCmdSetSampleMaskEXT(commands, VK_SAMPLE_COUNT_1_BIT, &SAMPLES);
   vkCmdSetAlphaToCoverageEnableEXT(commands, VK_FALSE);
   vkCmdSetColorBlendEnableEXT(commands, 0, 1, &NO_BLEND);
   vkCmdSetColorWriteMaskEXT(commands, 0, 1, &WRITES);
}

// The values and where they are, from the first to the last pixel of each: a lost draw, another shader, state or area look different
template <typename Value>
std::string DescribePixels(const std::byte* data, uint32_t size)
{
   struct Area
   {
      uint32_t count = 0, left = UINT32_MAX, top = UINT32_MAX, right = 0, bottom = 0;
   };

   std::map<Value, Area> areas;
   for (uint32_t i = 0; i < size * size; i++)
   {
      Value value = {};
      memcpy(&value, data + i * sizeof(value), sizeof(value));
      Area& area = areas[value];
      area = {area.count + 1, std::min(area.left, i % size), std::min(area.top, i / size), std::max(area.right, i % size), std::max(area.bottom, i / size)};
   }
   std::string text;
   for (const auto& [value, area] : areas)
   {
      text += std::to_string(value) + " in " + std::to_string(area.count) + " pixels of (" + std::to_string(area.left) + ", " + std::to_string(area.top) + ")-(" + std::to_string(area.right) + ", " +
         std::to_string(area.bottom) + "); ";
      if (text.size() > 600)
         return text + "... of " + std::to_string(areas.size()) + " values";
   }
   return text;
}

// Shader objects with a vertex input, to a target that Luma made larger than the game asked, which an event replaces with another one
void TestScaled(Test& test, HMODULE luma)
{
   constexpr uint32_t GAME_SIZE = 40; // Of Tracking.cpp's rule
   constexpr VkShaderStageFlagBits STAGES[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   constexpr const char* NAMES[] = {"PositionVS", "TargetPS"};
   VkShaderEXT shaders[2] = {};
   for (size_t i = 0; i < std::size(STAGES); i++)
   {
      const std::vector<char> code = ReadShader(NAMES[i]);
      const VkShaderCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
         .stage = STAGES[i],
         .nextStage = i == 0 ? VkShaderStageFlags(VK_SHADER_STAGE_FRAGMENT_BIT) : 0,
         .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
         .codeSize = code.size(),
         .pCode = code.data(),
         .pName = NAMES[i]};
      Check(vkCreateShadersEXT(device, 1, &info, nullptr, &shaders[i]), "a graphics shader object");
   }
   // The lower right quarter
   constexpr float POSITIONS[][2] = {{0.f, 0.f}, {2.f, 0.f}, {0.f, 2.f}};
   constexpr VkVertexInputBindingDescription2EXT BINDING = {
      .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, .stride = sizeof(POSITIONS[0]), .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1};
   constexpr VkVertexInputAttributeDescription2EXT ATTRIBUTE = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, .format = VK_FORMAT_R32G32_SFLOAT};
   constexpr VkDeviceSize OFFSET = 0;
   const Buffer vertices = CreateBuffer(sizeof(POSITIONS), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   memcpy(vertices.data, POSITIONS, sizeof(POSITIONS));
   const Target target = CreateTarget(1, TARGET_USAGE, FORMAT, GAME_SIZE), other = CreateTarget(1, TARGET_USAGE, FORMAT, GAME_SIZE);
   const Buffer pixels = CreateBuffer(GAME_SIZE * GAME_SIZE * sizeof(float), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   Get<void (*)(VkImageView)>(luma, "LumaTrackingView")(other.view);
   for (const auto& [view, step, what] : {std::tuple(TrackingStep::None, TrackingStep::None, "shader objects to a scaled target"),
           std::tuple(TrackingStep::None, TrackingStep::Passes, "the same after passes of Luma's"), std::tuple(TrackingStep::View, TrackingStep::None, "the same to another scaled one than the game's"),
           std::tuple(TrackingStep::View, TrackingStep::Passes, "that one after passes of Luma's")})
   {
      const Target& drawn = view == TrackingStep::View ? other : target;
      test.Run([&](VkCommandBuffer commands) {
         test.BeginPass(commands, {&other, 1}, 1, GAME_SIZE); // Clears it
         vkCmdEndRendering(commands);
         test.set_step(view);
         test.BeginPass(commands, {&target, 1}, 1, GAME_SIZE);
         test.set_step(TrackingStep::None);
         SetObjectState(commands, GAME_SIZE);
         vkCmdSetVertexInputEXT(commands, 1, &BINDING, 1, &ATTRIBUTE);
         vkCmdBindVertexBuffers(commands, 0, 1, &vertices.buffer, &OFFSET);
         vkCmdBindShadersEXT(commands, 2, STAGES, shaders);
         ExpectPasses(what, test.Draw(commands, step), step == TrackingStep::Passes, step == TrackingStep::Passes);
         vkCmdEndRendering(commands);
         Transition(commands, drawn.image, TARGET_LAYOUT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(commands, drawn.image, GAME_SIZE, GAME_SIZE, pixels);
      });
      uint32_t wrong = 0;
      for (uint32_t i = 0; i < GAME_SIZE * GAME_SIZE; i++)
      {
         float value = 0.f;
         memcpy(&value, pixels.data + i * sizeof(value), sizeof(value));
         wrong += value != (i % GAME_SIZE >= GAME_SIZE / 2 && i / GAME_SIZE >= GAME_SIZE / 2 ? 0.5f : 0.f);
      }
      Expect(std::string(what) + ": wrong pixels", wrong, 0u);
      if (wrong != 0)
         printf("       %s\n       %s\n", DescribePixels<float>(pixels.data, GAME_SIZE).c_str(), Get<const char* (*)()>(luma, "LumaTrackingState")());
   }
   for (const VkShaderEXT shader : shaders)
      vkDestroyShaderEXT(device, shader, nullptr);
}

// Without Luma: the driver's own way from a pipeline back to shader objects, in the ways Luma could bring them back. By the spec the first is enough: the
// bind takes the pipeline away and makes undefined what it had static, so all the state is set after it. AMD's driver needs the second, which is Luma's.
// `row`: the way to start at, with `first_step` of it. Negative for shader objects without a pipeline and the first two ways alone.
void TestRestores(Test& test, VkPipeline compute, bool has_mesh, int row, int first_step)
{
   constexpr VkShaderStageFlagBits STAGES[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
      VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT};
   const std::span<const VkShaderStageFlagBits> pipeline_stages = std::span(STAGES).first(5), all_stages = std::span(STAGES).first(has_mesh ? 7 : 5);
   using Named = std::pair<VkShaderStageFlagBits, const char*>;

   struct Shaders
   {
      bool Has(VkShaderStageFlagBits stage) const { return std::ranges::contains(stages, stage); }

      std::vector<VkShaderStageFlagBits> stages;
      std::vector<VkShaderEXT> handles;
   };

   std::vector<VkShaderEXT> created;
   const auto create = [&](std::initializer_list<Named> named, bool linked = false) {
      Shaders shaders;
      std::vector<std::vector<char>> codes;
      std::vector<VkShaderCreateInfoEXT> infos;
      for (const auto& [stage, name] : named)
      {
         codes.push_back(ReadShader(name));
         shaders.stages.push_back(stage);
         if (!infos.empty())
            infos.back().nextStage = stage;
         infos.push_back({.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
            .flags = linked ? VK_SHADER_CREATE_LINK_STAGE_BIT_EXT : 0u,
            .stage = stage,
            .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
            .codeSize = codes.back().size(),
            .pCode = codes.back().data(),
            .pName = name});
         if (stage == VK_SHADER_STAGE_MESH_BIT_EXT && !shaders.Has(VK_SHADER_STAGE_TASK_BIT_EXT))
            infos.back().flags |= VK_SHADER_CREATE_NO_TASK_SHADER_BIT_EXT;
      }
      shaders.handles.resize(infos.size());
      Check(vkCreateShadersEXT(device, uint32_t(infos.size()), infos.data(), nullptr, shaders.handles.data()), "graphics shader objects");
      created.append_range(shaders.handles);
      return shaders;
   };
   constexpr Named VERTEX = {VK_SHADER_STAGE_VERTEX_BIT, "TriangleVS"}, PIXEL = {VK_SHADER_STAGE_FRAGMENT_BIT, "TargetPS"};
   const Shaders game = create({VERTEX, PIXEL}), copies = create({VERTEX, PIXEL}), luma = create({VERTEX, {VK_SHADER_STAGE_FRAGMENT_BIT, "TwoTargetsPS"}});
   // Core's
   std::map<VkShaderStageFlagBits, VkShaderEXT> others;
   for (const auto& [flag, stage] : {std::pair(VK_SHADER_STAGE_VERTEX_BIT, Luma::ShaderStage::Vertex), std::pair(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, Luma::ShaderStage::Hull),
           std::pair(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, Luma::ShaderStage::Domain), std::pair(VK_SHADER_STAGE_GEOMETRY_BIT, Luma::ShaderStage::Geometry),
           std::pair(VK_SHADER_STAGE_FRAGMENT_BIT, Luma::ShaderStage::Pixel), std::pair(VK_SHADER_STAGE_TASK_BIT_EXT, Luma::ShaderStage::Amplification),
           std::pair(VK_SHADER_STAGE_MESH_BIT_EXT, Luma::ShaderStage::Mesh)})
   {
      if (!std::ranges::contains(all_stages, flag))
         continue;
      const std::span<const uint32_t> code = Luma::Shaders::Variants::Vulkan::GetOtherShader(stage);
      const VkShaderCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
         .stage = flag,
         .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
         .codeSize = code.size_bytes(),
         .pCode = code.data(),
         .pName = "main"};
      Check(vkCreateShadersEXT(device, 1, &info, nullptr, &others[flag]), "a shader object of Core's");
      created.push_back(others[flag]);
   }

   // As Luma's fullscreen pass: a render pass with two targets
   constexpr VkFormat LUMA_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
   const Target targets[] = {CreateTarget(1, TARGET_USAGE, LUMA_FORMAT), CreateTarget(1, TARGET_USAGE, LUMA_FORMAT)};
   const VkAttachmentDescription attachment = {.format = LUMA_FORMAT,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .finalLayout = TARGET_LAYOUT};
   const VkAttachmentDescription attachments[] = {attachment, attachment};
   constexpr VkAttachmentReference REFERENCES[] = {{0, TARGET_LAYOUT}, {1, TARGET_LAYOUT}};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 2, .pColorAttachments = REFERENCES};
   const VkRenderPassCreateInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2, .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &subpass};
   const VkRenderPass pass = CREATE(RenderPass, pass_info);
   const VkImageView views[] = {targets[0].view, targets[1].view};
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, TARGET_SIZE, TARGET_SIZE, views);
   const VkPipelineShaderStageCreateInfo vertex = GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
                                         pixel = GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TwoTargetsPS"), "TwoTargetsPS");
   const auto create_pipeline = [&](VkPipelineLayout layout, std::span<const VkDynamicState> dynamic) {
      GraphicsPipelineState state(layout, pass, vertex, pixel);
      state.blend.attachmentCount = 2;
      if (!dynamic.empty())
      {
         state.dynamic.dynamicStateCount = uint32_t(dynamic.size());
         state.dynamic.pDynamicStates = dynamic.data();
         state.viewports.viewportCount = state.viewports.scissorCount = 0;
      }
      return state.Create();
   };
   const VkPipeline pipeline = create_pipeline(test.empty_layout, {}), dynamic_pipeline = create_pipeline(test.empty_layout, COMMON_STATES), other_pipeline = create_pipeline(test.other_layout, {});

   const auto synchronize = [](VkCommandBuffer commands) {
      constexpr VkMemoryBarrier BARRIER = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
   };
   const auto resume = [&](VkCommandBuffer commands) {
      const VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = test.target.view,
         .imageLayout = TARGET_LAYOUT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      const VkRenderingInfo rendering = {
         .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = AREA, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color};
      vkCmdBeginRendering(commands, &rendering);
   };
   const auto bind = [&](VkCommandBuffer commands, const Shaders& shaders) {
      vkCmdBindShadersEXT(commands, uint32_t(shaders.stages.size()), shaders.stages.data(), shaders.handles.data());
   };
   // `continued`: the render pass around it
   const auto execute = [&](VkCommandBuffer commands, VkRenderPass continued, const std::function<void(VkCommandBuffer)>& record) {
      const VkCommandBuffer secondary = AllocateCommands(test.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = continued};
      Begin(secondary, &inheritance, continued != VK_NULL_HANDLE);
      record(secondary);
      End(secondary);
      vkCmdExecuteCommands(commands, 1, &secondary);
   };

   enum Between
   {
      Nothing,
      Split, // The rendering ends and goes on
      Bound, // And a pipeline is bound
      Drawn, // And draws
      Luma // And a dispatch follows, as TrackingStep::Passes
   };

   enum class Pass
   {
      Pipeline,
      Secondary, // The bind and the draw in a command buffer of their own
      Emptied, // An empty one after it: what is bound is undefined after any
      Objects // Shader objects instead of the pipeline
   };

   struct Way
   {
      std::string name;
      std::function<void(VkCommandBuffer)> bind; // The state follows
      VkPipeline pipeline = VK_NULL_HANDLE;
      Pass pass = Pass::Pipeline;
      bool ahead = false; // Of the rendering that goes on
      bool bound_before = true;
      const Shaders* shaders = nullptr; // The game's, `game` for null
   };

   // Core's in the stage, in all of the shaders' for none, then the shaders
   const auto bind_over = [&](const Shaders& shaders, std::optional<VkShaderStageFlagBits> only) {
      return [&, only](VkCommandBuffer commands) {
         Shaders bound;
         for (const VkShaderStageFlagBits stage : shaders.stages)
         {
            if (only.value_or(stage) != stage)
               continue;
            bound.stages.push_back(stage);
            bound.handles.push_back(others.at(stage));
         }
         bind(commands, bound);
         bind(commands, shaders);
      };
   };
   const auto bind_game = [&](VkCommandBuffer commands) { bind(commands, game); };
   std::vector<Way> ways = {
      {"the shaders bound again (the spec's)", bind_game, pipeline},
      {"Core's in each stage, then the shaders (Luma's)", bind_over(game, std::nullopt), pipeline},
      {"the shaders bound again ahead of the rendering", bind_game, pipeline, Pass::Pipeline, true},
      {"the shaders bound twice",
         [&](VkCommandBuffer commands) {
            bind(commands, game);
            bind(commands, game);
         },
         pipeline},
      {"each stage bound in its own call",
         [&](VkCommandBuffer commands) {
            for (size_t i = 0; i < game.stages.size(); i++)
               vkCmdBindShadersEXT(commands, 1, &game.stages[i], &game.handles[i]);
         },
         pipeline},
      {"all stages bound to null, then the shaders",
         [&](VkCommandBuffer commands) {
            constexpr VkShaderEXT NOTHING[std::size(STAGES)] = {};
            vkCmdBindShadersEXT(commands, uint32_t(pipeline_stages.size()), pipeline_stages.data(), NOTHING);
            bind(commands, game);
         },
         pipeline},
      {"all stages bound without an array, then the shaders",
         [&](VkCommandBuffer commands) {
            vkCmdBindShadersEXT(commands, uint32_t(pipeline_stages.size()), pipeline_stages.data(), nullptr);
            bind(commands, game);
         },
         pipeline},
      {"another shader object in each stage, then the shaders",
         [&](VkCommandBuffer commands) {
            bind(commands, luma);
            bind(commands, game);
         },
         pipeline},
      {"copies of the shaders, never bound before", [&](VkCommandBuffer commands) { bind(commands, copies); }, pipeline},
      {"copies that draw no vertices, then the shaders",
         [&](VkCommandBuffer commands) {
            bind(commands, copies);
            SetObjectState(commands);
            vkCmdDraw(commands, 0, 1, 0, 0);
            bind(commands, game);
         },
         pipeline},
      {"a pipeline with dynamic states", bind_game, dynamic_pipeline},
      {"a pipeline with another layout than the shaders'", bind_game, other_pipeline},
      {"an empty secondary command buffer after the pass", bind_game, pipeline, Pass::Emptied},
      {"the pass in a secondary command buffer", bind_game, pipeline, Pass::Secondary},
      {"the pass with shader objects", bind_game, VK_NULL_HANDLE, Pass::Objects},
      // No way for Luma: whether what was bound before the pipeline matters
      {"the shaders never bound before the pipeline", bind_game, pipeline, Pass::Pipeline, false, false},
   };
   // Which stages it takes
   constexpr Named HULL = {VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, "CornerHS"}, DOMAIN_SHADER = {VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, "CornerDS"},
                   GEOMETRY = {VK_SHADER_STAGE_GEOMETRY_BIT, "CornerGS"}, TASK = {VK_SHADER_STAGE_TASK_BIT_EXT, "TriangleAS"}, MESH = {VK_SHADER_STAGE_MESH_BIT_EXT, "TriangleMS"};
   constexpr const char* STAGE_NAMES[] = {"vertex", "pixel", "hull", "domain", "geometry", "task", "mesh"}; // As STAGES
   std::vector<std::pair<std::string, std::initializer_list<Named>>> kinds;
   const std::initializer_list<Named> plain = {VERTEX, PIXEL}, tessellated = {VERTEX, HULL, DOMAIN_SHADER, PIXEL}, with_geometry = {VERTEX, GEOMETRY, PIXEL}, meshes = {MESH, PIXEL},
                                      with_task = {TASK, MESH, PIXEL};
   kinds = {{"vertex and pixel", plain}, {"tessellation", tessellated}, {"geometry", with_geometry}};
   if (has_mesh)
      kinds.insert(kinds.end(), {{"mesh", meshes}, {"task and mesh", with_task}});
   std::vector<std::unique_ptr<Shaders>> kept; // The ways point to them
   for (const auto& [kind, named] : kinds)
   {
      if (row < 0)
         break;
      for (const bool linked : {false, true})
      {
         const Shaders& shaders = *kept.emplace_back(std::make_unique<Shaders>(create(named, linked)));
         const std::string name = kind + (linked ? ", linked: " : ": ");
         ways.push_back({name + "bound again", [&](VkCommandBuffer commands) { bind(commands, shaders); }, pipeline, Pass::Pipeline, false, true, &shaders});
         for (size_t i = 0; i < std::size(STAGES); i++)
         {
            if (shaders.Has(STAGES[i]))
               ways.push_back({name + "Core's " + STAGE_NAMES[i] + " alone", bind_over(shaders, STAGES[i]), pipeline, Pass::Pipeline, false, true, &shaders});
         }
         ways.push_back({name + "Core's in each stage", bind_over(shaders, std::nullopt), pipeline, Pass::Pipeline, false, true, &shaders});
      }
   }

   ways.push_back({"Core's in each stage, then the shaders, ahead of the rendering", bind_over(game, std::nullopt), pipeline, Pass::Pipeline, true});

   const auto record_pass = [&](VkCommandBuffer commands, const Way& way, Between between) {
      const bool with_objects = way.pass == Pass::Objects, in_secondary = way.pass == Pass::Secondary;
      const auto bind_pass = [&](VkCommandBuffer to) { vkCmdBindPipeline(to, VK_PIPELINE_BIND_POINT_GRAPHICS, way.pipeline); };
      const auto draw_pass = [&](VkCommandBuffer to) {
         if (way.pipeline == dynamic_pipeline)
            SetCommonState(to);
         else
            test.SetRects(to);
         vkCmdDraw(to, 3, 1, 0, 0);
      };
      if (with_objects)
         bind(commands, luma);
      else if (!in_secondary)
         bind_pass(commands);
      else if (between == Bound)
         execute(commands, VK_NULL_HANDLE, bind_pass);
      if (between >= Drawn && with_objects)
      {
         constexpr VkBool32 NO_BLENDS[] = {VK_FALSE, VK_FALSE};
         constexpr VkColorComponentFlags WRITES[] = {0xF, 0xF};
         test.BeginPass(commands, targets);
         SetObjectState(commands);
         vkCmdSetColorBlendEnableEXT(commands, 0, 2, NO_BLENDS);
         vkCmdSetColorWriteMaskEXT(commands, 0, 2, WRITES);
         vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRendering(commands);
      }
      else if (between >= Drawn)
      {
         const VkRenderPassBeginInfo begin_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = framebuffer, .renderArea = AREA};
         vkCmdBeginRenderPass(commands, &begin_info, in_secondary ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
         if (in_secondary)
            execute(commands, pass, [&](VkCommandBuffer secondary) {
               bind_pass(secondary);
               draw_pass(secondary);
            });
         else
            draw_pass(commands);
         vkCmdEndRenderPass(commands);
      }
      if (between == Luma)
      {
         synchronize(commands);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.other_layout, 0, 1, &test.other_set, 0, nullptr);
         vkCmdDispatch(commands, 1, 1, 1);
      }
   };
   // What is on the target instead of the game's draw, empty when it's there
   const auto draw = [&](const Way& way, Between between) -> std::string {
      const Shaders& shaders = way.shaders ? *way.shaders : game;
      const bool has_patches = shaders.Has(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT);
      test.Run([&](VkCommandBuffer commands) {
         const auto set_state = [&] {
            SetObjectState(commands);
            if (!has_patches)
               return;
            vkCmdSetPrimitiveTopology(commands, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
            vkCmdSetPatchControlPointsEXT(commands, 3);
            vkCmdSetTessellationDomainOriginEXT(commands, VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT);
         };
         // A draw needs every stage bound that the device has, null where there's no shader. A pipeline ends that too.
         std::vector<VkShaderStageFlagBits> unused;
         std::ranges::copy_if(all_stages, std::back_inserter(unused), [&](VkShaderStageFlagBits stage) { return !shaders.Has(stage); });
         const auto unbind = [&] { vkCmdBindShadersEXT(commands, uint32_t(unused.size()), unused.data(), nullptr); };
         const auto restore = [&] {
            unbind();
            way.bind(commands);
            set_state();
         };
         unbind();
         test.BeginPass(commands, {&test.target, 1});
         if (way.bound_before)
         {
            bind(commands, shaders);
            set_state();
         }
         if (between != Nothing)
         {
            vkCmdEndRendering(commands);
            synchronize(commands);
            if (between >= Bound)
               record_pass(commands, way, between);
            if (way.pass == Pass::Emptied)
               execute(commands, VK_NULL_HANDLE, [](VkCommandBuffer) {});
            synchronize(commands);
            if (way.ahead)
               restore();
            resume(commands);
         }
         if (!way.ahead || between == Nothing)
            restore();
         if (shaders.Has(VK_SHADER_STAGE_MESH_BIT_EXT))
            vkCmdDrawMeshTasksEXT(commands, 1, 1, 1);
         else
            vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRendering(commands);
         test.Copy(commands, test.target);
      });
      for (uint32_t i = 0; i < TARGET_SIZE * TARGET_SIZE; i++)
      {
         if (test.Read<float>(i * sizeof(float)) != 0.5f)
            return DescribePixels<float>(test.result.data, TARGET_SIZE);
      }
      return {};
   };

   if (row < 0)
   {
      for (const auto& [between, name] : {std::pair(Nothing, "without Luma, shader objects alone"), std::pair(Split, "without Luma, shader objects after the rendering split")})
      {
         const std::string found = draw(ways[0], between);
         Report(found.empty(), name, found);
      }
      ways.resize(2);
      printf("  without Luma, back from a pipeline (it writes 0.25, the game's shader 0.5, the clear 0):\n");
   }
   // They fail nothing: Luma's own passes are checked with what the driver takes. Each step is named before it, for one that crashes.
   constexpr std::pair<Between, const char*> STEPS[] = {{Bound, "bound"}, {Drawn, "drawn"}, {Luma, "drawn and dispatched"}};
   for (size_t way = std::max(row, 0); way < ways.size(); way++)
   {
      for (size_t step = way == size_t(row) ? first_step : 0; step < std::size(STEPS); step++)
      {
         printf("  way %zu, step %zu, %s, %s:", way, step, ways[way].name.c_str(), STEPS[step].second);
         fflush(stdout);
         const std::string found = draw(ways[way], STEPS[step].first);
         printf(found.empty() ? " ok\n" : " LOST %s\n", found.c_str());
         fflush(stdout);
      }
   }
   for (const VkShaderEXT shader : created)
      vkDestroyShaderEXT(device, shader, nullptr);
}

// In the file that replaces ReplacedCS
void WriteReplacement(const std::string& from, const std::string& to)
{
   int changed = 0;
   for (const auto& entry : std::filesystem::directory_iterator("Luma/Shaders"))
   {
      if (!entry.path().filename().string().starts_with("ReplacedCS_0x"))
         continue;
      std::ifstream file(entry.path(), std::ios::binary);
      std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      file.close();
      if (const size_t at = text.find(from); at != std::string::npos)
      {
         text.replace(at, from.size(), to);
         std::ofstream(entry.path(), std::ios::binary) << text;
         changed++;
      }
   }
   Expect("the replacement's file is written", changed, 1);
}

// Replaced shaders the game binds without a pipeline
void TestShaderObjects(Test& test, HMODULE luma)
{
   const std::vector<char> compute_code = ReadShader("ReplacedCS"), vertex_code = ReadShader("TriangleVS"), pixel_code = ReadShader("LibraryPS");
   static constexpr VkDescriptorSetLayoutBinding BINDING = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
   constexpr VkDescriptorSetLayoutCreateInfo SET_INFO = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &BINDING};
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   Check(vkCreateDescriptorSetLayout(device, &SET_INFO, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
   const auto get_info = [](VkShaderStageFlagBits stage, const std::vector<char>& code, const char* name) {
      return VkShaderCreateInfoEXT{
         .sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT, .stage = stage, .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT, .codeSize = code.size(), .pCode = code.data(), .pName = name};
   };
   VkShaderCreateInfoEXT compute_info = get_info(VK_SHADER_STAGE_COMPUTE_BIT, compute_code, "ReplacedCS");
   compute_info.setLayoutCount = 1;
   compute_info.pSetLayouts = &set_layout;
   VkShaderEXT compute = VK_NULL_HANDLE;
   Check(vkCreateShadersEXT(device, 1, &compute_info, nullptr, &compute), "a compute shader object");
   vkDestroyDescriptorSetLayout(device, set_layout, nullptr); // Luma still needs it for its own
   const auto dispatch = [&](TrackingStep step, uint32_t passes) {
      test.Run([&](VkCommandBuffer commands) {
         constexpr VkShaderStageFlagBits STAGE = VK_SHADER_STAGE_COMPUTE_BIT;
         vkCmdBindShadersEXT(commands, 1, &STAGE, &compute);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &test.set, 0, nullptr);
         ExpectPasses("a dispatch of a replaced shader object", test.Dispatch(commands, step), 0, passes);
      });
      return test.Read<uint32_t>();
   };
   Expect("a dispatch with the replaced shader object", dispatch(TrackingStep::None, 0), 2u);
   Expect("the same after a pass of Luma's", dispatch(TrackingStep::Dispatch, 1), 2u);
   Expect("one with the game's", dispatch(TrackingStep::Original, 0), 1u);
   Expect("the same between passes of Luma's", dispatch(TrackingStep::OriginalPasses, 2), 1u);

   constexpr VkFormat UINT_FORMAT = VK_FORMAT_R32_UINT;
   constexpr VkShaderStageFlagBits STAGES[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   const Target target = CreateTarget(1, TARGET_USAGE, UINT_FORMAT);
   for (const bool linked : {false, true})
   {
      const std::string kind = linked ? " (linked)" : "";
      VkShaderCreateInfoEXT infos[] = {get_info(STAGES[0], vertex_code, "TriangleVS"), get_info(STAGES[1], pixel_code, "LibraryPS")};
      infos[0].nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
      infos[0].flags = infos[1].flags = linked ? VK_SHADER_CREATE_LINK_STAGE_BIT_EXT : 0u;
      VkShaderEXT shaders[2] = {};
      Check(vkCreateShadersEXT(device, 2, infos, nullptr, shaders), "graphics shader objects");
      const auto draw = [&](TrackingStep step, uint32_t draws, uint32_t dispatches) {
         test.Run([&](VkCommandBuffer commands) {
            test.BeginPass(commands, {&target, 1});
            SetObjectState(commands);
            vkCmdBindShadersEXT(commands, 2, STAGES, shaders);
            ExpectPasses("a draw of a replaced shader object" + kind, test.Draw(commands, step), draws, dispatches);
            vkCmdEndRendering(commands);
            test.Copy(commands, target);
         });
         return test.Read<uint32_t>();
      };
      Expect("a draw with the replaced shader object" + kind, draw(TrackingStep::None, 0, 0), 2u);
      const uint32_t after_passes = draw(TrackingStep::Passes, 1, 1);
      Expect("the same after passes of Luma's" + kind, after_passes, 2u);
      if (after_passes != 2)
      {
         printf("       %s\n       %s\n", DescribePixels<uint32_t>(test.result.data, TARGET_SIZE).c_str(), Get<const char* (*)()>(luma, "LumaTrackingState")());
         for (const auto& [step, draws, name] : {std::tuple(TrackingStep::Fullscreen, 1u, "the graphics one"), std::tuple(TrackingStep::Dispatch, 0u, "the compute one")})
         {
            draw(step, draws, 1 - draws);
            printf("       after %s alone: %s\n", name, DescribePixels<uint32_t>(test.result.data, TARGET_SIZE).c_str());
         }
      }
      Expect("one with the game's" + kind, draw(TrackingStep::Original, 0, 0), 4u);
      Expect("the same between passes of Luma's" + kind, draw(TrackingStep::OriginalPasses, 0, 2), 4u);
      for (const VkShaderEXT shader : shaders)
         vkDestroyShaderEXT(device, shader, nullptr);
   }

   const auto load = Get<void (*)(bool)>(luma, "LumaTrackingLoad");
   load(false);
   Expect("the game's while Luma's shaders are unloaded", dispatch(TrackingStep::None, 0), 1u);
   WriteReplacement("? 2 :", "? 6 :");
   load(true);
   // It's compiled below the normal priority, in 32 bit by another process: builds beside the test can hold it up
   const uint64_t start = GetTickCount64();
   uint32_t written = 0;
   while ((written = dispatch(TrackingStep::None, 0)) != 6 && GetTickCount64() - start < 60'000)
      test.present();
   Expect("the replaced one after its file changed", written, 6u);
   vkDestroyShaderEXT(device, compute, nullptr);
}

// Shader objects, a pipeline and the shader objects again, each to a part of the target, with Luma's passes before some of them
void TestMixed(Test& test, VkPipeline compute)
{
   constexpr VkShaderStageFlagBits STAGES[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   constexpr const char* NAMES[] = {"TriangleVS", "TargetPS"};
   VkShaderEXT shaders[2] = {};
   for (size_t i = 0; i < std::size(STAGES); i++)
   {
      const std::vector<char> code = ReadShader(NAMES[i]);
      const VkShaderCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
         .stage = STAGES[i],
         .nextStage = i == 0 ? VkShaderStageFlags(VK_SHADER_STAGE_FRAGMENT_BIT) : 0,
         .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
         .codeSize = code.size(),
         .pCode = code.data(),
         .pName = NAMES[i]};
      Check(vkCreateShadersEXT(device, 1, &info, nullptr, &shaders[i]), "a graphics shader object");
   }
   GraphicsPipelineState state(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("BlendedPS"), "BlendedPS"));
   const VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   state.info.pNext = &rendering;
   const VkPipeline pipeline = state.Create();
   constexpr float OBJECTS = 0.5f, PIPELINE = 4.f;
   constexpr VkRect2D PARTS[] = {{{0, 0}, {5, TARGET_SIZE}}, {{5, 0}, {5, TARGET_SIZE}}, {{10, 0}, {6, TARGET_SIZE}}};
   constexpr TrackingStep NONE = TrackingStep::None, PASSES = TrackingStep::Passes;
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);

   struct Case
   {
      const char* name;
      bool has_pipeline;
      TrackingStep steps[3];
   };

   for (const Case& tested : {Case{"three draws with shader objects, passes before each", false, {PASSES, PASSES, PASSES}}, Case{"a pipeline between shader objects", true, {NONE, NONE, NONE}},
           Case{"a pipeline between shader objects, passes before it", true, {NONE, PASSES, NONE}}, Case{"a pipeline between shader objects, passes after it", true, {NONE, NONE, PASSES}},
           Case{"a pipeline between shader objects, passes before each", true, {PASSES, PASSES, PASSES}}})
   {
      test.Run([&](VkCommandBuffer commands) {
         test.BeginPass(commands, {&test.target, 1});
         for (size_t i = 0; i < std::size(PARTS); i++)
         {
            if (tested.has_pipeline && i == 1)
            {
               vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
               test.SetRects(commands);
               vkCmdSetScissor(commands, 0, 1, &PARTS[i]);
            }
            else
            {
               if (tested.has_pipeline || i == 0)
               {
                  vkCmdBindShadersEXT(commands, 2, STAGES, shaders);
                  SetObjectState(commands);
               }
               vkCmdSetScissorWithCount(commands, 1, &PARTS[i]);
            }
            const bool passes = tested.steps[i] == PASSES;
            ExpectPasses(tested.name, test.Draw(commands, tested.steps[i]), passes, passes);
         }
         vkCmdEndRendering(commands);
         test.Copy(commands, test.target);
      });
      for (size_t i = 0; i < std::size(PARTS); i++)
      {
         const float found = test.Read<float>(PARTS[i].offset.x * sizeof(float)), wanted = tested.has_pipeline && i == 1 ? PIPELINE : OBJECTS;
         const std::string what = std::string(tested.name) + ", draw " + std::to_string(i + 1);
         // Its own mix is lost on AMD's driver without Luma too
         if (tested.has_pipeline && i == 2 && tested.steps[i] == NONE && properties.vendorID == 0x1002 && found == PIPELINE)
            printf("  note, the driver loses it: %s\n", what.c_str());
         else
            Expect(what, found, wanted);
      }
   }

   // The shader objects stay bound from one rendering to the next, and Luma can bring them back ahead of the one that draws with them
   struct Late
   {
      const char* name;
      std::optional<TrackingStep> first; // Of a draw in a rendering before it
      bool outside; // Passes between the two
      TrackingStep last;
   };

   for (const Late& tested : {Late{"a rendering after passes outside of any", std::nullopt, true, NONE}, Late{"a rendering after another one and passes outside", NONE, true, NONE},
           Late{"a rendering after one with passes and a skipped draw", TrackingStep::Skipped, false, NONE},
           Late{"the same, split by a compute pass", TrackingStep::Skipped, false, TrackingStep::Dispatch}})
   {
      test.Run([&](VkCommandBuffer commands) {
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.other_layout, 0, 1, &test.other_set, 0, nullptr);
         if (tested.first)
            test.BeginPass(commands, {&test.second_target, 1});
         vkCmdBindShadersEXT(commands, 2, STAGES, shaders);
         SetObjectState(commands);
         if (tested.first)
         {
            const bool passes = *tested.first != NONE;
            ExpectPasses(tested.name + std::string(", the first draw"), test.Draw(commands, *tested.first), passes, passes);
            vkCmdEndRendering(commands);
         }
         if (tested.outside)
            ExpectPasses(tested.name + std::string(", the dispatch"), test.Dispatch(commands, PASSES), 1, 1);
         test.BeginPass(commands, {&test.target, 1});
         ExpectPasses(tested.name + std::string(", its draw"), test.Draw(commands, tested.last), 0, tested.last == TrackingStep::Dispatch);
         vkCmdEndRendering(commands);
         test.Copy(commands, test.target);
      });
      const bool drawn = std::ranges::all_of(std::views::iota(0u, TARGET_SIZE * TARGET_SIZE), [&](uint32_t i) { return test.Read<float>(i * sizeof(float)) == OBJECTS; });
      Report(drawn, tested.name, drawn ? "" : DescribePixels<float>(test.result.data, TARGET_SIZE));
   }
   for (const VkShaderEXT shader : shaders)
      vkDestroyShaderEXT(device, shader, nullptr);
}

// Descriptors pushed with a template, and a shader without a pipeline
void TestBinds(Test& test, HMODULE luma, bool has_shader_objects)
{
   constexpr VkDescriptorSetLayoutBinding BINDING = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
   const VkDescriptorSetLayout set_layout = CreateSetLayout({&BINDING, 1}, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   constexpr VkDescriptorUpdateTemplateEntry ENTRY = {.descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
   const VkDescriptorUpdateTemplateCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
      .descriptorUpdateEntryCount = 1,
      .pDescriptorUpdateEntries = &ENTRY,
      .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE,
      .pipelineLayout = layout};
   const VkDescriptorUpdateTemplate update_template = CREATE(DescriptorUpdateTemplate, info);
   const VkDescriptorBufferInfo buffer = {.buffer = test.result.buffer, .range = VK_WHOLE_SIZE};
   const VkPipeline compute = CreateComputePipeline(layout, LoadShader("PlainCS"), "PlainCS");
   memset(test.result.data, 0, sizeof(uint32_t));
   test.Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      vkCmdPushDescriptorSetWithTemplateKHR(commands, update_template, layout, 0, &buffer);
      vkCmdDispatch(commands, 1, 1, 1);
   });
   const std::string pushed = Get<const char* (*)()>(luma, "LumaTrackingPushed")();
   Report(pushed == "1 0 7", "a push with a template is told as its writes", pushed);
   Expect("the shader has them", test.Read<uint32_t>(), 3u);

   if (!has_shader_objects)
      return printf("  no shader objects on this gpu\n"), void();
   const std::vector<char> code = ReadShader("PlainCS");
   const VkDescriptorSetLayout plain_layout = CreateSetLayout({&BINDING, 1});
   const VkShaderCreateInfoEXT shader_info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
      .codeSize = code.size(),
      .pCode = code.data(),
      .pName = "PlainCS",
      .setLayoutCount = 1,
      .pSetLayouts = &plain_layout};
   const auto count_shaders = Get<int (*)(const char*)>(luma, "LumaTrackingShaders");
   const auto has_object = Get<bool (*)(VkShaderEXT, const char*)>(luma, "LumaTrackingHasShaderObject");
   count_shaders("PlainCS");
   VkShaderEXT shader = VK_NULL_HANDLE;
   Check(vkCreateShadersEXT(device, 1, &shader_info, nullptr, &shader), "vkCreateShadersEXT");
   Report(has_object(shader, "PlainCS"), "a shader object is told with its shader");
   Expect("its code is told", count_shaders("PlainCS"), 1);
   memset(test.result.data, 0, sizeof(uint32_t));
   test.Run([&](VkCommandBuffer commands) {
      constexpr VkShaderStageFlagBits STAGE = VK_SHADER_STAGE_COMPUTE_BIT;
      vkCmdBindShadersEXT(commands, 1, &STAGE, &shader);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &test.set, 0, nullptr);
      ExpectPasses("a dispatch of one, which has no replaced shader to undo", test.Dispatch(commands, TrackingStep::Original), 0, 0);
   });
   Expect("it runs", test.Read<uint32_t>(), 3u);
   vkDestroyShaderEXT(device, shader, nullptr);
   Report(!has_object(shader, "PlainCS"), "its end is told");
}

// Shaders can't write sRGB: only a view that says it's read is valid
void TestSrgb(Test& test, HMODULE luma)
{
   constexpr VkFormat SRGB = VK_FORMAT_R8G8B8A8_SRGB;
   constexpr VkImageUsageFlags USAGE = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
   VkImageCreateInfo info = GetImageInfo(TARGET_SIZE, TARGET_SIZE, SRGB, USAGE);
   info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
   const VkImage image = CreateBoundImage(info);
   Get<void (*)(VkImage, VkFormat, VkImageUsageFlags)>(luma, "LumaTrackingSource")(image, SRGB, USAGE);
   test.Run([&](VkCommandBuffer commands) {
      Transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      ExpectPasses("a pass that reads an sRGB storage image of the game's", test.DrawAlone(commands, TrackingStep::Source), 0, 1);
   });
}

// What recording a draw costs the CPU, the module's callback included. Nothing is submitted.
void MeasureDraws(const Test& test)
{
   constexpr int ROUNDS = 50, DRAWS = 10'000;
   const VkCommandBuffer commands = AllocateCommands(test.pool);
   int64_t best = INT64_MAX, frequency = 0;
   QueryPerformanceFrequency(reinterpret_cast<LARGE_INTEGER*>(&frequency));
   for (int round = 0; round < ROUNDS; round++)
   {
      Begin(commands);
      test.BeginPass(commands, {&test.target, 1});
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.triangle);
      LARGE_INTEGER start, end;
      QueryPerformanceCounter(&start);
      for (int draw = 0; draw < DRAWS; draw++)
         vkCmdDraw(commands, 3, 1, 0, 0);
      QueryPerformanceCounter(&end);
      best = std::min(best, end.QuadPart - start.QuadPart);
      vkCmdEndRendering(commands);
      End(commands);
   }
   printf("a draw takes %.1f ns\n", double(best) * 1e9 / double(frequency) / DRAWS);
}

// A real one: it freezes the screen for some seconds, and can take the whole driver along
void LoseDevice(const Test& test)
{
   const VkPipeline endless = CreateComputePipeline(test.layout, LoadShader("EndlessCS"), "EndlessCS");
   memset(test.result.data, 0, 8);
   const VkCommandBuffer commands = AllocateCommands(test.pool);
   Begin(commands);
   vkCmdFillBuffer(commands, test.result.buffer, 16, 16, 1);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, endless);
   vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &test.set, 0, nullptr);
   vkCmdDispatch(commands, 1, 1, 1);
   vkCmdFillBuffer(commands, test.result.buffer, 32, 16, 1);
   End(commands);
   Submit(test.queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, test.fence);
   const VkResult result = vkWaitForFences(device, 1, &test.fence, VK_TRUE, 60'000'000'000);
   Report(result == VK_ERROR_DEVICE_LOST, "a dispatch without an end", "the wait returned " + std::to_string(result));
   memset(test.result.data + 4, 0xFF, 4); // In case it still runs
   EndApp(); // Without destroying what the GPU may still use
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>", argc);
   const bool with_luma = strcmp(argv[2], "none") != 0;
   // With Development.Validation.Dred: "dred" reports at the end, "cost" measures a draw, "lose" loses the device
   const std::string mode = with_luma && argc > 3 ? argv[3] : "";
   const bool is_plain = mode == "cost" || mode == "lose"; // The driver's own report and time
   SetEnvironmentVariableA("LUMA_TEST_TRACKING", "1");
   const HMODULE luma = with_luma ? LoadLibraryA(argv[2]) : nullptr;
   if (with_luma)
   {
      if (!luma)
         Fail("the module's vulkan-1.dll", GetLastError());
      const std::string failed = Get<const char* (*)()>(luma, "LumaTrackingCheck")();
      Report(failed.empty(), "what is followed of a game's commands", failed);
      if (is_plain)
         CreateInstance("Luma tracking test", VK_API_VERSION_1_3, nullptr);
      else
         CreateInstance("Luma tracking test", VK_API_VERSION_1_3, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   }
   else
      CreateInstance("Luma tracking test", VK_API_VERSION_1_3, &OnMessage);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain;
   if (with_luma)
   {
      swapchain.window = CreateAppWindow(L"Luma Vulkan tracking test", 160, 90);
      swapchain.surface = CreateSurface(swapchain.window, family);
   }
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
      VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME};
   const bool has_shader_objects = HasExtension(VK_EXT_SHADER_OBJECT_EXTENSION_NAME), has_vertex_input = HasExtension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
   if (has_vertex_input)
      extensions.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
   if (has_shader_objects)
      extensions.push_back(VK_EXT_SHADER_OBJECT_EXTENSION_NAME);
   VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vertex_input = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT, .vertexInputDynamicState = VK_TRUE};
   void* const optional = has_vertex_input ? &vertex_input : nullptr;
   VkPhysicalDeviceShaderObjectFeaturesEXT shader_objects = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT, .pNext = optional, .shaderObject = VK_TRUE};
   VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT libraries = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
      .pNext = has_shader_objects ? &shader_objects : optional,
      .graphicsPipelineLibrary = VK_TRUE};
   VkPhysicalDeviceConditionalRenderingFeaturesEXT conditional = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT, .pNext = &libraries, .conditionalRendering = VK_TRUE};
   VkPhysicalDeviceTransformFeedbackFeaturesEXT feedback = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, .pNext = &conditional, .transformFeedback = VK_TRUE};
   VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR local_read = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR, .pNext = &feedback, .dynamicRenderingLocalRead = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &local_read, .dynamicRendering = VK_TRUE, .maintenance4 = VK_TRUE};
   // The stages beyond the vertex and the pixel shader, without Luma alone: every draw with shader objects has to bind those that are on
   const bool has_mesh = !with_luma && has_shader_objects && HasExtension(VK_EXT_MESH_SHADER_EXTENSION_NAME);
   if (has_mesh)
      extensions.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
   const VkPhysicalDeviceMeshShaderFeaturesEXT mesh = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT, .pNext = const_cast<VkPhysicalDeviceVulkan13Features*>(&features13), .taskShader = VK_TRUE, .meshShader = VK_TRUE};
   const VkPhysicalDeviceFeatures features = {.geometryShader = !with_luma, .tessellationShader = !with_luma, .occlusionQueryPrecise = VK_TRUE};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = has_mesh ? static_cast<const void*>(&mesh) : &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data(),
      .pEnabledFeatures = &features});
   VK_TRACKING_FUNCTIONS(LOAD_DEVICE)
   if (has_shader_objects)
   {
      VK_SHADER_OBJECT_FUNCTIONS(LOAD_DEVICE)
   }
   if (has_mesh)
   {
      VK_MESH_FUNCTIONS(LOAD_DEVICE)
   }
   if (has_vertex_input || has_shader_objects)
   {
      VK_VERTEX_INPUT_FUNCTIONS(LOAD_DEVICE)
   }

   Test test = {.queue = GetQueue(family), .pool = CreateCommandPool(family), .fence = CreateFence()};
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(std::span(BINDINGS).first(1)), other_set_layout = CreateSetLayout(BINDINGS);
   const VkDescriptorPool set_pool = CreateSetPool(2, SIZES);
   test.result = CreateBuffer(TARGET_SIZE * TARGET_SIZE * sizeof(float) * 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   test.layout = CreatePipelineLayout({&set_layout, 1});
   test.other_layout = CreatePipelineLayout({&other_set_layout, 1});
   test.set = AllocateSet(set_pool, set_layout);
   test.other_set = AllocateSet(set_pool, other_set_layout);
   const VkDescriptorBufferInfo buffer_info = {.buffer = test.result.buffer, .range = VK_WHOLE_SIZE};
   for (const VkDescriptorSet set : {test.set, test.other_set})
   {
      const VkWriteDescriptorSet write = {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer_info};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   }
   test.target = CreateTarget();
   test.second_target = CreateTarget();
   test.empty_layout = CreatePipelineLayout({});
   GraphicsPipelineState triangle(test.empty_layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TargetPS"), "TargetPS"));
   const VkPipelineRenderingCreateInfo rendering = GetRendering(1);
   triangle.info.pNext = &rendering;
   test.triangle = triangle.Create();
   const VkPipeline compute = CreateComputePipeline(test.other_layout, LoadShader("PlainCS"), "PlainCS");

   if (!with_luma)
   {
      if (has_shader_objects)
      {
         test.set_step = [](TrackingStep) {};
         TestRestores(test, compute, has_mesh, argc > 3 ? atoi(argv[3]) : -1, argc > 4 ? atoi(argv[4]) : 0);
      }
      else
         printf("  skipped: shader objects without Luma, the device has none\n");
      DestroyDevice();
      EndApp();
   }
   test.set_step = Get<void (*)(TrackingStep)>(luma, "LumaTrackingSet");
   test.get_result = Get<TrackingResult (*)()>(luma, "LumaTrackingGet");
   const auto is_ready = Get<bool (*)(VkDevice, const char*)>(luma, "LumaVariantsReady");
   swapchain.Create(160, 90);
   const VkCommandBuffer frame = AllocateCommands(test.pool);
   const VkSemaphore acquired = CreateSemaphoreObject();
   test.present = [&] {
      PumpMessages();
      const uint32_t image = swapchain.Acquire(acquired);
      Begin(frame);
      ClearForPresent(frame, swapchain.images[image]);
      End(frame);
      Submit(test.queue, frame, acquired, swapchain.rendered[image], test.fence);
      Present(test.queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(test.fence);
   };
   // In a 32 bit app they compile while it presents: 20 seconds beside other apps, without a cache
   const uint64_t start = GetTickCount64();
   do
   {
      if (GetTickCount64() - start > 60'000)
         Fail("Luma's shaders aren't compiled", 0);
      test.present();
   } while (!is_ready(device, "ReplacedCS") || !is_ready(device, "LibraryPS") || !is_ready(device, "BrightPS"));
   if (mode == "cost")
      MeasureDraws(test);
   if (mode == "lose")
      LoseDevice(test);
   if (is_plain)
   {
      DestroyDevice(swapchain.handle);
      EndApp();
   }

   TestStrides(test);
   TestScopes(test, compute);
   TestEvent(test);
   TestCommands(test, luma, compute);
   TestSubpasses(test);
   TestLayers(test);
   TestLocations(test);
   TestSets(test, compute);
   TestSrgb(test, luma);
   TestOriginal(test);
   TestEdits(test);
   TestObjects(test, luma);
   TestBinds(test, luma, has_shader_objects);
   TestResources(test, luma);
   TestSwitches(test, luma);
   TestOverrides(test, false);
   TestOverrides(test, true);
   TestUpgradedOriginal(test);
   if (has_vertex_input)
      TestVertexInput(test);
   else
      printf("  skipped: dynamic vertex input, the device has no extension for it\n");
   if (has_shader_objects)
   {
      TestScaled(test, luma);
      TestMixed(test, compute);
      TestShaderObjects(test, luma); // Last: it changes a replacement
   }
   if (mode == "dred")
   {
      test.Run([&](VkCommandBuffer) { test.set_step(TrackingStep::End); });
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      Report(Get<bool (*)(VkDevice)>(luma, "LumaReportLost")(device), "each device that is lost is known to be, and only the first is reported");
   }

   DestroyDevice(swapchain.handle);
   EndApp();
}
