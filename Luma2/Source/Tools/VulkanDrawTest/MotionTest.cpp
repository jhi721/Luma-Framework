// The motion vectors that Luma makes of a game's draws, read back from its target: objects move by exact fractions of the target from one frame to the
// next, in each of the ways a game can move them. Then what gets none, with its reason, and what they cost.
// Usage: MotionTest.exe nvidia|amd <the module's vulkan-1.dll> [cost]. Exit code: the failures.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Hooks/Vulkan/VulkanNewExtensions.hpp"
#include "Motion.hpp"
#include "PresentLayer.hpp"

namespace {
// clang-format off
#define VK_MOTION_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindVertexBuffers2) X(vkCmdDrawIndirect) X(vkCmdDrawIndirectCount) X(vkCmdDrawIndexedIndirectCount) \
   X(vkCmdPushDescriptorSetKHR) X(vkCmdSetPrimitiveTopology) \
   X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) X(vkCmdSetCullMode) X(vkCmdSetDepthCompareOp) \
   X(vkCmdWriteTimestamp) X(vkGetBufferDeviceAddress)
#define VK_SHADER_OBJECT_FUNCTIONS(X) X(vkCreateShadersEXT) X(vkDestroyShaderEXT) X(vkCmdBindShadersEXT)
#define VK_GENERATED_FUNCTIONS(X) X(vkCreateIndirectCommandsLayoutEXT) X(vkDestroyIndirectCommandsLayoutEXT) X(vkGetGeneratedCommandsMemoryRequirementsEXT) \
   X(vkCmdExecuteGeneratedCommandsEXT)
#define LUMA_MOTION_FUNCTIONS(X) X(Set, void, const MotionOptions*) X(EndFrame, bool, bool) X(EndScene, bool, MotionScene*) X(SetCamera, void, const float*) X(RestartView, void) \
   X(Release, void) X(Stats, void, MotionStats*) X(Refusals, uint32_t, const char*) X(HistoryBytes, uint64_t) X(Fills, uint32_t) X(RefusesConfigs, bool)
// clang-format on
VK_MOTION_FUNCTIONS(DECLARE)
VK_SHADER_OBJECT_FUNCTIONS(DECLARE)
DECLARE(vkCmdDrawMultiEXT)
DECLARE(vkCmdDrawMultiIndexedEXT)
DECLARE(vkCmdDrawMeshTasksEXT)

constexpr VkStructureType HEAP_FEATURES = VkStructureType(1000135009);
#ifndef VK_EXT_descriptor_heap
struct VkPhysicalDeviceDescriptorHeapFeaturesEXT
{
   VkStructureType sType = HEAP_FEATURES;
   void* pNext = nullptr;
   VkBool32 descriptorHeap = VK_FALSE;
   VkBool32 descriptorHeapCaptureReplay = VK_FALSE;
};
#endif

VK_GENERATED_FUNCTIONS(DECLARE)
DECLARE(vkCmdSetVertexInputEXT)

struct
{
#define DECLARE_LUMA(name, result, ...) result (*name)(__VA_ARGS__) = nullptr;
   LUMA_MOTION_FUNCTIONS(DECLARE_LUMA)
} luma_motion;

constexpr int SIZE = 64;
constexpr float TEXEL = 1.f / SIZE; // Of the target in UV, 2 of them are one in NDC
constexpr float MARKER = 65504.f;
constexpr VkFormat COLOR = VK_FORMAT_R32_SFLOAT, DEPTH = VK_FORMAT_D32_SFLOAT, DEPTH_STENCIL = VK_FORMAT_D32_SFLOAT_S8_UINT, VECTORS = VK_FORMAT_R16G16_SFLOAT;
constexpr VkRect2D AREA = {{0, 0}, {SIZE, SIZE}};
constexpr VkImageLayout REST = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // Of Luma's textures

enum Reject
{
   NoScene = 1,
   DepthTest,
   Blend,
   Size = 6,
   Create,
   Shaders,
   OtherCamera = 10
};

struct Object
{
   float camera[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float world[12] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
};

// In texels of the target from its center
Object At(int x, int y, float z = 0.f, int camera_x = 0, int camera_y = 0)
{
   Object object;
   object.world[3] = 2 * x * TEXEL;
   object.world[7] = 2 * y * TEXEL;
   object.world[11] = z;
   object.camera[3] = 2 * camera_x * TEXEL;
   object.camera[7] = 2 * camera_y * TEXEL;
   return object;
}

struct Vertex
{
   float position[3];
   uint32_t bone = 0;
};

constexpr float HALF = 0.25f; // 8 texels
constexpr Vertex QUAD[] = {{{-HALF, -HALF, 0.5f}}, {{HALF, -HALF, 0.5f}}, {{HALF, HALF, 0.5f}}, {{-HALF, HALF, 0.5f}}};
constexpr uint16_t INDICES[] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7, 0, 0, 0};

struct Target
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

Target CreateTarget(VkFormat format, VkImageAspectFlags aspects, VkImageUsageFlags usage, int size = SIZE, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, uint32_t layers = 1)
{
   VkImageCreateInfo info = GetImageInfo(size, size, format, usage);
   info.samples = samples;
   info.arrayLayers = layers;
   const VkImage image = CreateBoundImage(info);
   const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image,
      .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {aspects, 0, 1, 0, layers}};
   return {image, CREATE(ImageView, view)};
}

float ReadHalf(uint16_t bits)
{
   const int exponent = bits >> 10 & 31, mantissa = bits & 1023;
   const float value = exponent == 0 ? std::ldexp(float(mantissa), -24) : exponent == 31 ? INFINITY
                                                                                         : std::ldexp(float(mantissa + 1024), exponent - 25);
   return bits & 0x8000 ? -value : value;
}

// Those of the cases below that the device has, with their feature
std::vector<std::string> extensions_of_cases;

// Whether the device has the extension the case needs. Check.py knows which cases a card skips.
bool CanTest(const char* extension, const char* what)
{
   if (std::ranges::contains(extensions_of_cases, extension))
      return true;
   printf("  skipped: %s, the device has no %s\n", what, extension);
   return false;
}

using Recorder = std::function<void(VkCommandBuffer)>;

enum class Source
{
   Module,
   Inline, // The code in place of a module
   Libraries,
};

struct PipelineOptions
{
   const char* vertex = "MotionUniformVS";
   const char* vertex_entry = nullptr; // The shader's name by default
   VkShaderStageFlagBits vertex_stage = VK_SHADER_STAGE_VERTEX_BIT; // Or a mesh shader
   const char* pixel = "MotionPS";
   VkPipelineLayout layout = VK_NULL_HANDLE; // The test's by default
   VkRenderPass pass = VK_NULL_HANDLE; // Dynamic rendering without one
   Source source = Source::Module;
   bool vertices = true;
   std::optional<uint32_t> offset_stride = {}; // The vertices are in the second binding, after an offset per instance
   bool depth_test = true, depth_write = true;
   VkCompareOp compare = VK_COMPARE_OP_LESS;
   float depth_bias = 0.f;
   VkColorComponentFlags color_mask = 0xF;
   std::optional<VkBlendFactor> blend = {}; // Alpha blended, with this for what is behind it
   VkBlendFactor blend_source = VK_BLEND_FACTOR_SRC_ALPHA;
   bool stencil_test = false;
   bool has_depth = true; // Its pass
   bool fixed_rects = false;
   int size = SIZE; // Of those
   uint32_t rects = 1;
   uint32_t view_mask = 0;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   std::vector<VkDynamicState> dynamic = {};
   std::vector<std::pair<VkShaderStageFlagBits, const char*>> stages = {}; // Between the two
   VkPipelineCreateFlags flags = 0;
   bool heaps = false; // Its descriptors are in heaps: it has no layout
};

struct PassOptions
{
   VkRenderPass pass = VK_NULL_HANDLE; // With its framebuffer
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   Target color, depth;
   VkSubpassContents contents = VK_SUBPASS_CONTENTS_INLINE;
   VkAttachmentStoreOp depth_store = VK_ATTACHMENT_STORE_OP_STORE;
   bool load = false;
   uint32_t view_mask = 0;
   int size = SIZE;
};

// What a frame left
struct Result
{
   bool has_scene = false;
   MotionScene scene;
   std::vector<std::array<float, 2>> vectors;
   std::vector<float> color;
   std::vector<std::array<uint8_t, 2>> masks;
};

// Pixels that have the vector, those of a later one over the ones before it
struct Quad
{
   int x = 0, y = 0; // From the center
   std::array<float, 2> vector = {}; // In texels
   int half = SIZE / 8;
};

struct Test
{
   VkPipeline CreatePipeline(const PipelineOptions& options) const
   {
      GraphicsPipelineState state(options.heaps ? VK_NULL_HANDLE : options.layout ? options.layout
                                                                                  : layout,
         options.pass, GetStage(options.vertex_stage, VK_NULL_HANDLE, options.vertex_entry ? options.vertex_entry : options.vertex),
         GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader(options.pixel), options.pixel));
      const std::vector<char> code = ReadShader(options.vertex);
      const VkShaderModuleCreateInfo inline_code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
      if (options.source == Source::Inline)
         state.stages[0].pNext = &inline_code;
      else
         state.stages[0].module = LoadShader(options.vertex);
      std::vector<VkPipelineShaderStageCreateInfo> stages = {state.stages[0]};
      for (const auto& [stage, name] : options.stages)
         stages.push_back(GetStage(stage, LoadShader(name), name));
      stages.push_back(state.stages[1]);
      state.info.stageCount = uint32_t(stages.size());
      state.info.pStages = stages.data();
      constexpr VkPipelineTessellationStateCreateInfo PATCHES = {.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .patchControlPoints = 3};
      state.info.pTessellationState = &PATCHES;

      constexpr VkVertexInputBindingDescription BINDING = {0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
      constexpr VkVertexInputAttributeDescription ATTRIBUTES[] = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32_UINT, offsetof(Vertex, bone)}};
      if (options.vertices)
      {
         state.vertex_input.vertexBindingDescriptionCount = 1;
         state.vertex_input.pVertexBindingDescriptions = &BINDING;
         state.vertex_input.vertexAttributeDescriptionCount = uint32_t(std::size(ATTRIBUTES));
         state.vertex_input.pVertexAttributeDescriptions = ATTRIBUTES;
      }
      const VkVertexInputBindingDescription bindings[] = {{0, options.offset_stride.value_or(0), VK_VERTEX_INPUT_RATE_INSTANCE}, {1, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX}};
      constexpr VkVertexInputAttributeDescription OFFSETS[] = {{0, 1, VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32_SFLOAT, 0}};
      if (options.offset_stride)
      {
         state.vertex_input.vertexBindingDescriptionCount = state.vertex_input.vertexAttributeDescriptionCount = 2;
         state.vertex_input.pVertexBindingDescriptions = bindings;
         state.vertex_input.pVertexAttributeDescriptions = OFFSETS;
      }
      state.assembly.topology = options.topology;
      state.multisample.rasterizationSamples = options.samples;
      state.depth_stencil.depthTestEnable = options.depth_test;
      state.depth_stencil.depthWriteEnable = options.depth_write;
      state.depth_stencil.depthCompareOp = options.compare;
      state.rasterization.depthBiasEnable = options.depth_bias != 0.f;
      state.rasterization.depthBiasConstantFactor = options.depth_bias;
      state.depth_stencil.stencilTestEnable = options.stencil_test;
      state.depth_stencil.front.compareOp = state.depth_stencil.back.compareOp = VK_COMPARE_OP_ALWAYS;
      if (options.blend)
         state.targets[0] = {.blendEnable = VK_TRUE, .srcColorBlendFactor = options.blend_source, .dstColorBlendFactor = *options.blend, .colorWriteMask = 0xF};
      state.targets[0].colorWriteMask = options.color_mask;
      const VkViewport viewport = {.width = float(options.size), .height = float(options.size), .maxDepth = 1.f};
      const VkRect2D area = {{0, 0}, {uint32_t(options.size), uint32_t(options.size)}};
      std::vector<VkDynamicState> dynamic = options.dynamic;
      state.viewports.viewportCount = state.viewports.scissorCount = options.rects;
      if (options.fixed_rects)
      {
         state.viewports.pViewports = &viewport;
         state.viewports.pScissors = &area;
      }
      else
         dynamic.insert(dynamic.end(), {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});
      state.dynamic.dynamicStateCount = uint32_t(dynamic.size());
      state.dynamic.pDynamicStates = dynamic.data();
      VkPipelineRenderingCreateInfo rendering = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .viewMask = options.view_mask, .colorAttachmentCount = 1, .pColorAttachmentFormats = &COLOR, .depthAttachmentFormat = options.has_depth ? DEPTH : VK_FORMAT_UNDEFINED};
      constexpr VkPipelineCreateFlags2CreateInfoKHR HEAPS = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, .flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT};
      if (options.heaps)
         rendering.pNext = &HEAPS;
      if (!options.pass)
         state.info.pNext = &rendering;
      state.info.flags = options.flags;
      if (options.source != Source::Libraries)
         return state.Create();

      // The vertex shader's half, the pixel shader's, and the two as one
      std::array<VkPipeline, 2> halves = {};
      constexpr VkGraphicsPipelineLibraryFlagsEXT SUBSETS[] = {
         VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
         VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
      for (size_t i = 0; i < halves.size(); i++)
      {
         VkPipelineRenderingCreateInfo own_rendering = rendering; // The validation layer writes to a library's
         const VkGraphicsPipelineLibraryCreateInfoEXT library = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = &own_rendering, .flags = SUBSETS[i]};
         VkGraphicsPipelineCreateInfo info = state.info;
         info.pNext = &library;
         info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
         info.stageCount = 1;
         info.pStages = &stages[i];
         Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &halves[i]), "a pipeline library");
      }
      const VkPipelineLibraryCreateInfoKHR linked = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .pNext = &rendering, .libraryCount = uint32_t(halves.size()), .pLibraries = halves.data()};
      const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &linked, .layout = state.info.layout};
      VkPipeline pipeline = VK_NULL_HANDLE;
      Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "a linked pipeline");
      for (const VkPipeline made : {halves[0], halves[1], pipeline})
         cleanup.push_back([made] { vkDestroyPipeline(device, made, nullptr); });
      return pipeline;
   }

   static void SetRects(VkCommandBuffer commands, bool flipped = false, int size = SIZE)
   {
      const VkViewport viewport = {.y = flipped ? float(size) : 0.f, .width = float(size), .height = flipped ? -float(size) : float(size), .maxDepth = 1.f};
      const VkRect2D area = {{0, 0}, {uint32_t(size), uint32_t(size)}};
      vkCmdSetViewport(commands, 0, 1, &viewport);
      vkCmdSetScissor(commands, 0, 1, &area);
   }

   void BeginPass(VkCommandBuffer commands, const PassOptions& pass) const
   {
      const VkRect2D area = {{0, 0}, {uint32_t(pass.size), uint32_t(pass.size)}};
      constexpr VkClearValue CLEARS[] = {{.color = {}}, {.depthStencil = {1.f, 0}}};
      if (pass.pass)
      {
         const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = pass.pass,
            .framebuffer = pass.framebuffer,
            .renderArea = area,
            .clearValueCount = uint32_t(std::size(CLEARS)),
            .pClearValues = CLEARS};
         vkCmdBeginRenderPass(commands, &begin, pass.contents);
      }
      else
      {
         if (!pass.load)
            Transition(commands, pass.color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         // All of its layers, unlike Transition
         const VkImageMemoryBarrier depth_barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = pass.load ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = pass.depth.image,
            .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS}};
         if (pass.depth.image)
            vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &depth_barrier);
         const VkAttachmentLoadOp load = pass.load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
         const VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = pass.color.view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = load,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .clearValue = CLEARS[0]};
         const VkRenderingAttachmentInfo depth = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = pass.depth.view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            .loadOp = load,
            .storeOp = pass.depth_store,
            .clearValue = CLEARS[1]};
         const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .flags = pass.contents == VK_SUBPASS_CONTENTS_INLINE ? 0u : VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
            .renderArea = area,
            .layerCount = 1,
            .viewMask = pass.view_mask,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color,
            .pDepthAttachment = pass.depth.image ? &depth : nullptr};
         vkCmdBeginRendering(commands, &rendering);
      }
      if (pass.contents == VK_SUBPASS_CONTENTS_INLINE)
         SetRects(commands, false, pass.size);
   }

   static void EndPass(VkCommandBuffer commands, const PassOptions& pass)
   {
      if (pass.pass)
         vkCmdEndRenderPass(commands);
      else
         vkCmdEndRendering(commands);
   }

   // The commands of a scene of one pass
   Recorder InPass(const PassOptions& pass, const Recorder& draws) const
   {
      return [this, pass, draws](VkCommandBuffer commands) {
         BeginPass(commands, pass);
         draws(commands);
         EndPass(commands, pass);
         // The depth is where the pass leaves it
         if (pass.pass)
            Transition(commands, pass.depth.image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
      };
   }

   void Submit(VkCommandBuffer commands) const
   {
      ::Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
      WaitAndReset(fence);
   }

   // A frame of the game's with its scene, and its reads
   Result Run(const Recorder& scene, VkImage color, VkCommandBufferUsageFlags usage = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) const
   {
      luma_motion.EndFrame(true);
      const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = usage};
      Check(vkBeginCommandBuffer(frame_commands, &begin), "vkBeginCommandBuffer");
      scene(frame_commands);
      Result result;
      result.has_scene = luma_motion.EndScene(&result.scene) && result.scene.width >= SIZE && result.scene.height >= SIZE; // As much of it is read
      const VkImageLayout color_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      if (color)
      {
         Transition(frame_commands, color, color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(frame_commands, color, SIZE, SIZE, readback, 0);
         Transition(frame_commands, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color_layout);
      }
      if (result.has_scene && result.scene.image)
      {
         Transition(frame_commands, result.scene.image, REST, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(frame_commands, result.scene.image, SIZE, SIZE, readback, SIZE * SIZE * sizeof(float));
         Transition(frame_commands, result.scene.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, REST);
      }
      constexpr VkDeviceSize MASKS = SIZE * SIZE * sizeof(float) * 2;
      if (result.has_scene && result.scene.masks)
      {
         Transition(frame_commands, result.scene.masks, REST, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(frame_commands, result.scene.masks, SIZE, SIZE, readback, MASKS);
         Transition(frame_commands, result.scene.masks, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, REST);
      }
      End(frame_commands);
      Submit(frame_commands);
      const auto* colors = reinterpret_cast<const float*>(readback.data);
      const auto* vectors = reinterpret_cast<const uint16_t*>(colors + SIZE * SIZE);
      if (color)
         result.color.assign(colors, colors + SIZE * SIZE);
      for (int i = 0; result.has_scene && result.scene.image && i < SIZE * SIZE; i++)
         result.vectors.push_back({ReadHalf(vectors[i * 2]), ReadHalf(vectors[i * 2 + 1])});
      for (int i = 0; result.has_scene && result.scene.masks && i < SIZE * SIZE; i++)
         result.masks.push_back({uint8_t(readback.data[MASKS + size_t(i) * 2]), uint8_t(readback.data[MASKS + size_t(i) * 2 + 1])});
      return result;
   }

   static MotionStats GetStats()
   {
      MotionStats stats;
      luma_motion.Stats(&stats);
      return stats;
   }

   // The scene until all of its draws have their pipelines, then its moved one. `stats` are the last one's.
   Result Move(const std::function<Recorder(bool)>& scene, VkImage color, MotionStats* stats = nullptr) const
   {
      const Recorder still = scene(false);
      const uint64_t start = GetTickCount64();
      for (int i = 0; i < 3 || GetStats().rejected[Create] != 0; i++)
      {
         if (GetTickCount64() - start > 30'000)
            Fail("the pipelines for the motion vectors aren't made", 0);
         Run(still, VK_NULL_HANDLE);
         if (i > 3)
            Sleep(1);
      }
      if (const uint64_t took = GetTickCount64() - start; took > 1'000)
         printf("  the next one's pipelines took %llu ms\n", took); // A driver's compiler beside the PC's other work
      const Recorder moved = scene(true);
      const Result result = Run(moved, color);
      // The next one's begin ends it
      Run(moved, VK_NULL_HANDLE);
      if (stats)
         *stats = GetStats();
      return result;
   }

   // A scene of one pass whose draws depend on whether they moved, compared with what it must show
   MotionStats Expect(const std::string& what, const PassOptions& pass, const std::function<void(VkCommandBuffer, bool)>& draws, std::span<const Quad> quads) const
   {
      MotionStats stats;
      const Result result = Move([&](bool moved) { return InPass(pass, [&draws, moved](VkCommandBuffer commands) { draws(commands, moved); }); }, pass.color.image, &stats);
      ExpectVectors(what, result, quads);
      return stats;
   }

   static void ExpectVectors(const std::string& what, const Result& result, std::span<const Quad> quads, float background = 0.f, uint32_t columns = 1)
   {
      if (result.vectors.empty())
         return Report(false, what, "the scene has no motion vectors");
      int wrong = 0;
      std::string first;
      for (int y = 0; y < SIZE; y++)
      {
         for (int x = 0; x < SIZE; x++)
         {
            std::array<float, 2> wanted = {background, background};
            for (const Quad& quad : quads)
            {
               const int left = x - SIZE / 2 - quad.x, top = y - SIZE / 2 - quad.y;
               if (left >= -quad.half && left < quad.half && top >= -quad.half && top < quad.half && x % columns == 0)
                  wanted = {quad.vector[0] * TEXEL, quad.vector[1] * TEXEL};
            }
            const std::array<float, 2>& found = result.vectors[size_t(y) * SIZE + x];
            // A driver may round to a half float in either direction
            if (std::abs(found[0] - wanted[0]) <= std::abs(wanted[0]) / 1024.f + 1e-6f && std::abs(found[1] - wanted[1]) <= std::abs(wanted[1]) / 1024.f + 1e-6f)
               continue;
            if (wrong++ == 0)
               first = "(" + std::to_string(found[0] / TEXEL) + ", " + std::to_string(found[1] / TEXEL) + ") instead of (" + std::to_string(wanted[0] / TEXEL) + ", " +
                  std::to_string(wanted[1] / TEXEL) + ") texels at " + std::to_string(x) + ", " + std::to_string(y);
         }
      }
      Report(wrong == 0, what, wrong == 0 ? "" : std::to_string(wrong) + " wrong, the first one " + first);
   }

   // The game's own image: where its quads are
   static void ExpectColor(const std::string& what, const std::vector<float>& color, std::span<const Quad> quads)
   {
      int wrong = 0;
      for (int i = 0; i < SIZE * SIZE; i++)
      {
         const bool covered = std::ranges::any_of(quads, [&](const Quad& quad) {
            const int left = i % SIZE - SIZE / 2 - quad.x, top = i / SIZE - SIZE / 2 - quad.y;
            return left >= -quad.half && left < quad.half && top >= -quad.half && top < quad.half;
         });
         wrong += color.empty() || color[i] != (covered ? 0.5f : 0.f);
      }
      Report(wrong == 0, what, wrong == 0 ? "" : std::to_string(wrong) + " texels are wrong");
   }

   void SetObject(uint32_t slot, const Object& object) const { memcpy(uniforms.data + size_t(slot) * SLOT, &object, sizeof(object)); }

   void SetBone(uint32_t slot, int x, int y) const { memcpy(storage.data + slot * sizeof(Object::world), At(x, y).world, sizeof(Object::world)); }

   void BindSlot(VkCommandBuffer commands, uint32_t slot) const
   {
      const uint32_t offset = slot * SLOT;
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &offset);
   }

   void Bind(VkCommandBuffer commands, VkPipeline pipeline, VkBuffer vertices, VkDeviceSize offset = 0) const
   {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      vkCmdBindVertexBuffers(commands, 0, 1, &vertices, &offset);
      vkCmdBindIndexBuffer(commands, indices.buffer, 0, VK_INDEX_TYPE_UINT16);
      BindSlot(commands, 0);
   }

   // One quad with its constants in the first slot
   void DrawQuad(VkCommandBuffer commands, VkPipeline pipeline) const
   {
      Bind(commands, pipeline, quad.buffer);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
   }

   static constexpr uint32_t SLOT = 256, SLOTS = 2048;
   VkQueue queue = VK_NULL_HANDLE;
   uint32_t family = 0;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer frame_commands = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   Buffer readback, uniforms, storage, indices, cpu_vertices; // The CPU's
   Buffer quad; // The GPU's alone
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkDescriptorSet set = VK_NULL_HANDLE;
   PassOptions plain, other, baked; // Dynamic rendering but for the last one
   VkPipeline uniform = VK_NULL_HANDLE;
};

MotionOptions options;

void SetOptions(const MotionOptions& wanted)
{
   options = wanted;
   luma_motion.Set(&options);
}

VkRenderPass CreateScenePass(bool two_subpasses = false)
{
   const VkAttachmentDescription attachments[] = {{.format = COLOR,
                                                     .samples = VK_SAMPLE_COUNT_1_BIT,
                                                     .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                     .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                     .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                                     .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      // The game has no use for it after the pass
      {.format = DEPTH_STENCIL,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}};
   const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, depth = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthStencilAttachment = &depth};
   const VkSubpassDescription subpasses[] = {subpass, subpass};
   constexpr VkPipelineStageFlags STAGES = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   constexpr VkAccessFlags READS = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
   constexpr VkPipelineStageFlags OUTPUTS = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   constexpr VkAccessFlags TARGETS = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   const uint32_t last = two_subpasses ? 1 : 0;
   const VkSubpassDependency dependencies[] = {{VK_SUBPASS_EXTERNAL, 0, STAGES, OUTPUTS, VK_ACCESS_MEMORY_WRITE_BIT, TARGETS}, {last, VK_SUBPASS_EXTERNAL, OUTPUTS, STAGES, TARGETS, READS},
      {0, 1, OUTPUTS, OUTPUTS, TARGETS, TARGETS, VK_DEPENDENCY_BY_REGION_BIT}};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(std::size(attachments)),
      .pAttachments = attachments,
      .subpassCount = two_subpasses ? 2u : 1u,
      .pSubpasses = subpasses,
      .dependencyCount = two_subpasses ? 3u : 2u,
      .pDependencies = dependencies};
   return CREATE(RenderPass, info);
}

// Half as large as the others
PassOptions CreateSmallPass()
{
   return {.color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, SIZE / 2),
      .depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, SIZE / 2),
      .size = SIZE / 2};
}

// ---- What moves ----

void TestConstants(Test& test)
{
   constexpr Quad MOVED[] = {{2, -4, {-2.f, 4.f}}};
   const auto draw_with = [&](VkPipeline pipeline) {
      return [&test, pipeline](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, moved ? At(2, -4) : At(0, 0));
         test.DrawQuad(commands, pipeline);
      };
   };
   MotionStats stats = test.Expect("a uniform the game writes over each frame", test.plain, draw_with(test.uniform), MOVED);
   Report(stats.draws == 1 && stats.matched == 1 && stats.camera_only == 0 && stats.uncopied == 0, "its object is found in the last frame");
   const VkPipeline baked = test.CreatePipeline({.pass = test.baked.pass});
   SetOptions({.scene = test.baked.depth.image});
   test.Expect("the same in a render pass that keeps no depth", test.baked, draw_with(baked), MOVED);
   SetOptions({.scene = test.plain.depth.image});
   if (CanTest(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, "a pipeline with its code in place of a module"))
      test.Expect("a pipeline with its code in place of a module", test.plain, draw_with(test.CreatePipeline({.source = Source::Inline})), MOVED);
   if (CanTest(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, "a pipeline linked from libraries"))
      test.Expect("a pipeline linked from libraries", test.plain, draw_with(test.CreatePipeline({.source = Source::Libraries})), MOVED);
   test.Expect("a pipeline with its own viewport", test.plain, draw_with(test.CreatePipeline({.fixed_rects = true})), MOVED);

   const Result still = test.Move([&](bool) { return test.InPass(test.plain, [&](VkCommandBuffer commands) { draw_with(test.uniform)(commands, false); }); }, test.plain.color.image);
   Test::ExpectVectors("a still object has none", still, {});
   SetOptions({.scene = test.plain.depth.image, .can_fill = true});
   const Result marked = test.Move([&](bool) { return test.InPass(test.plain, [&](VkCommandBuffer commands) { draw_with(test.uniform)(commands, false); }); }, test.plain.color.image);
   constexpr Quad STILL[] = {{}};
   Test::ExpectVectors("nor has it the marker of what no draw covers", marked, STILL, MARKER);
   Report(marked.scene.has_marker && !still.scene.has_marker, "the scene tells that it has the marker");
   Report(marked.scene.has_device_depth && !still.scene.has_device_depth, "then it has a depth for the fill to write");
   constexpr Quad CENTER[] = {{}};
   Test::ExpectColor("the game's image is its own", marked.color, CENTER);

   SetOptions({.scene = test.plain.depth.image, .constants = 2});
   const VkPipeline push = test.CreatePipeline({.vertex = "MotionPushVS"});
   stats = test.Expect("push constants", test.plain, [&](VkCommandBuffer commands, bool moved) {
         const Object object = moved ? At(2, -4) : At(0, 0);
         test.Bind(commands, push, test.quad.buffer);
         vkCmdPushConstants(commands, test.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(object), &object);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, MOVED);
   Report(stats.untransformed == 0, "their transform is read");

   // DXVK pushes what changed, so how much a draw has depends on the command buffer's earlier ones
   constexpr std::byte MORE[16] = {};
   const VkPipelineLayout more_layout = CreatePipelineLayout({&test.set_layout, 1}, {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Object) + sizeof(MORE)});
   const VkPipeline more_pushes = test.CreatePipeline({.vertex = "MotionPushVS", .layout = more_layout});
   for (const bool more_last_frame : {true, false})
   {
      stats = test.Expect(more_last_frame ? "push constants of which last frame had more" : "push constants of which this frame has more", test.plain, [&](VkCommandBuffer commands, bool moved) {
            const Object object = moved ? At(2, -4) : At(0, 0);
            test.Bind(commands, more_pushes, test.quad.buffer);
            if (moved != more_last_frame)
               vkCmdPushConstants(commands, more_layout, VK_SHADER_STAGE_VERTEX_BIT, sizeof(object), sizeof(MORE), MORE);
            vkCmdPushConstants(commands, more_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(object), &object);
            vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, MOVED);
      Report(stats.matched == 1, "it is the same object");
   }
   SetOptions({.scene = test.plain.depth.image});

   // Another set layout: without a pool's set
   constexpr VkDescriptorSetLayoutBinding BINDING = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT};
   const VkDescriptorSetLayout set_layout = CreateSetLayout({&BINDING, 1}, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   const VkPipeline pushed = test.CreatePipeline({.layout = layout});
   test.Expect("a pushed descriptor", test.plain, [&](VkCommandBuffer commands, bool moved) {
         // In another place than the last frame's
         test.SetObject(moved ? 5 : 3, moved ? At(2, -4) : At(0, 0));
         const VkDescriptorBufferInfo buffer = {test.uniforms.buffer, (moved ? 5u : 3u) * Test::SLOT, sizeof(Object)};
         const VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &buffer};
         constexpr VkDeviceSize OFFSET = 0;
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pushed);
         vkCmdBindVertexBuffers(commands, 0, 1, &test.quad.buffer, &OFFSET);
         vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
         vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &write);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, MOVED);

   constexpr VkDeviceSize COPY = 6 * sizeof(uint16_t);
   const Buffer stream = CreateBuffer(COPY * 2, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   for (const VkDeviceSize offset : {VkDeviceSize(0), COPY})
      memcpy(stream.data + offset, INDICES, size_t(COPY));
   test.Expect("indices the CPU writes to another place", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, moved ? At(2, -4) : At(0, 0));
         test.Bind(commands, test.uniform, test.quad.buffer);
         vkCmdBindIndexBuffer(commands, stream.buffer, moved ? COPY : 0, VK_INDEX_TYPE_UINT16);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, MOVED);
}

void TestBuffers(Test& test)
{
   test.SetObject(0, At(0, 0));
   const VkPipeline instanced = test.CreatePipeline({.vertex = "MotionInstancedVS"});
   constexpr Quad INSTANCES[] = {{-14, -16, {-2.f, 0.f}}, {16, 14, {0.f, 2.f}}};
   test.Expect("instances from a storage buffer, at another first one", test.plain, [&](VkCommandBuffer commands, bool moved) {
         const uint32_t first = moved ? 3 : 1;
         test.SetBone(first, moved ? -14 : -16, -16);
         test.SetBone(first + 1, 16, moved ? 14 : 16);
         test.Bind(commands, instanced, test.quad.buffer);
         vkCmdDrawIndexed(commands, 6, 2, 0, 0, first); }, INSTANCES);

   const VkPipeline skinned = test.CreatePipeline({.vertex = "MotionSkinnedVS"});
   Vertex mesh[8];
   for (size_t i = 0; i < std::size(mesh); i++)
   {
      mesh[i] = QUAD[i % 4];
      mesh[i].bone = uint32_t(i / 4);
   }
   memcpy(test.cpu_vertices.data, mesh, sizeof(mesh));
   constexpr Quad BONES[] = {{-12, -8, {-4.f, -8.f}}, {16, 0, {}}};
   test.Expect("bones that move alone", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetBone(0, moved ? -12 : -16, moved ? -8 : -16);
         test.SetBone(1, 16, 0);
         test.Bind(commands, skinned, test.cpu_vertices.buffer);
         vkCmdDrawIndexed(commands, 12, 1, 0, 0, 0); }, BONES);

   // The last bone is at the same place in both: of the buffer's end, then of the whole buffer
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(BINDINGS, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   const VkPipeline last = test.CreatePipeline({.vertex = "MotionLastVS", .layout = layout});
   constexpr Quad LAST[] = {{-12, -8, {-4.f, -8.f}}};
   test.Expect("a buffer with more in it than in the last frame", test.plain, [&](VkCommandBuffer commands, bool moved) {
         constexpr VkDeviceSize OFFSET = 0;
         test.SetBone(84, moved ? -12 : -16, moved ? -8 : -16);
         const VkDescriptorBufferInfo buffers[] = {{test.uniforms.buffer, 0, sizeof(Object)}, {test.storage.buffer, moved ? 0u : 3840u, VK_WHOLE_SIZE}};
         std::array<VkWriteDescriptorSet, 2> writes;
         for (uint32_t i = 0; i < writes.size(); i++)
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1, .descriptorType = BINDINGS[i].descriptorType, .pBufferInfo = &buffers[i]};
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, last);
         vkCmdBindVertexBuffers(commands, 0, 1, &test.quad.buffer, &OFFSET);
         vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
         vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, uint32_t(writes.size()), writes.data());
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, LAST);

   constexpr Quad MOVED[] = {{4, 2, {-4.f, -2.f}}};
   const VkPipeline stream = test.CreatePipeline({.vertex = "MotionStreamVS", .vertices = false});
   SetOptions({.scene = test.plain.depth.image, .streamed_vertices = true});
   test.Expect("vertices a shader fetches, at another first one", test.plain, [&](VkCommandBuffer commands, bool moved) {
         const uint32_t first = moved ? 6 : 0;
         for (uint32_t i = 0; i < 6; i++)
         {
            const Vertex& vertex = QUAD[INDICES[i]];
            const float position[4] = {vertex.position[0] + (moved ? 8 * TEXEL : 0.f), vertex.position[1] + (moved ? 4 * TEXEL : 0.f), vertex.position[2], 1.f};
            memcpy(test.storage.data + (first + i) * sizeof(position), position, sizeof(position));
         }
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, stream);
         test.BindSlot(commands, 0);
         vkCmdDraw(commands, 6, 1, first, 0); }, MOVED);
   SetOptions({.scene = test.plain.depth.image});
}

// Which only the GPU can write to, without another use than the copies to it
Buffer CreateGpuBuffer(VkDeviceSize size, VkBufferUsageFlags usage)
{
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   const VkBuffer buffer = CREATE(Buffer, info);
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer, &requirements);
   const bool has_address = usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
   constexpr VkMemoryAllocateFlagsInfo WITH_ADDRESS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, has_address ? &WITH_ADDRESS : nullptr);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
   const VkBufferDeviceAddressInfo info_of_address = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
   return {.buffer = buffer, .address = has_address ? vkGetBufferDeviceAddress(device, &info_of_address) : 0};
}

VkBuffer CreateGpuVertices(VkDeviceSize size) { return CreateGpuBuffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT).buffer; }

void WaitForCopies(VkCommandBuffer commands)
{
   const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

// MotionAddress.vert's constants
struct Registers
{
   float c[64][4] = {};
};

// Its object at a place from the camera, both in texels. The camera only moves the world: Unreal Engine 3's own matrices don't have its position.
Registers GetRegisters(int x, int y, int camera_x = 0, int camera_y = 0)
{
   Registers registers;
   for (size_t i = 0; i < 4; i++)
      registers.c[i][i] = 1.f;
   const float translation[] = {-2 * camera_x * TEXEL, -2 * camera_y * TEXEL};
   for (size_t i = 0; i < 3; i++)
      registers.c[6 + i][i] = 1.f;
   for (size_t i = 0; i < 2; i++)
   {
      registers.c[5][i] = translation[i];
      registers.c[9][i] = 2 * (i == 0 ? x : y) * TEXEL + translation[i];
   }
   registers.c[9][3] = 1.f;
   for (uint32_t bone = 0; bone < 8; bone++)
   {
      for (size_t i = 0; i < 3; i++)
         registers.c[10 + bone * 3 + i][i] = 1.f;
   }
   return registers;
}

void SetBone(Registers& registers, uint32_t bone, int x, int y)
{
   registers.c[10 + bone * 3][3] = 2 * x * TEXEL;
   registers.c[11 + bone * 3][3] = 2 * y * TEXEL;
}

// Constants that each draw has at an address of its own, uploaded from a ring before the pass, as DXVK does. Luma reads them as the draws are recorded.
void TestAddresses(Test& test)
{
   constexpr VkPushConstantRange PUSHES = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
   constexpr uint32_t PLACES = 24, PER_FRAME = 4;
   const VkPipelineLayout layout = CreatePipelineLayout({}, PUSHES);
   const VkPipeline pipeline = test.CreatePipeline({.vertex = "MotionAddress", .vertex_entry = "main", .layout = layout});
   const Buffer ring = CreateBuffer(PLACES * sizeof(Registers), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   const Buffer constants = CreateGpuBuffer(PLACES * sizeof(Registers), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
   const auto copy_buffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(GetDeviceFunction("vkCmdCopyBuffer"));
   uint32_t place = 0;
   // A frame's draws of the mesh, each with its constants. With `apart` each has a draw key of its own: objects with the same one can be taken for each other.
   const auto draw = [&](VkBuffer vertices, uint32_t indices, std::vector<Registers> draws, bool apart = false) -> Recorder {
      return [&, vertices, indices, draws, apart](VkCommandBuffer commands) {
         const uint32_t first = place;
         place = (place + PER_FRAME) % PLACES;
         for (uint32_t i = 0; i < draws.size(); i++)
         {
            const VkBufferCopy region = {(first + i) * sizeof(Registers), (PLACES - 1 - first - i) * sizeof(Registers), sizeof(Registers)};
            memcpy(ring.data + region.srcOffset, &draws[i], sizeof(Registers));
            copy_buffer(commands, ring.buffer, constants.buffer, 1, &region);
         }
         WaitForCopies(commands);
         test.BeginPass(commands, test.plain);
         constexpr VkDeviceSize OFFSET = 0;
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         vkCmdBindVertexBuffers(commands, 0, 1, &vertices, &OFFSET);
         vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
         for (uint32_t i = 0; i < draws.size(); i++)
         {
            const VkDeviceAddress address = constants.address + (PLACES - 1 - first - i) * sizeof(Registers);
            vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_VERTEX_BIT, 16, sizeof(address), &address);
            vkCmdDrawIndexed(commands, indices, apart ? i + 1 : 1, 0, 0, 0);
         }
         vkCmdEndRendering(commands);
      };
   };
   const auto expect = [&](const std::string& what, const Recorder& still, const Recorder& moved, std::span<const Quad> quads) {
      MotionStats stats;
      const Result result = test.Move([&](bool is_moved) { return is_moved ? moved : still; }, test.plain.color.image, &stats);
      Test::ExpectVectors(what, result, quads);
      return stats;
   };
   SetOptions({.scene = test.plain.depth.image, .constants = 3});
   constexpr Quad MOVED[] = {{2, -4, {-2.f, 4.f}}};
   MotionStats stats = expect("constants by an address in the push constants", draw(test.quad.buffer, 6, {GetRegisters(0, 0)}), draw(test.quad.buffer, 6, {GetRegisters(2, -4)}), MOVED);
   Report(stats.matched == 1 && stats.untransformed == 0 && stats.uncopied == 0, "their transform is read from their upload");

   Vertex mesh[8];
   for (size_t i = 0; i < std::size(mesh); i++)
   {
      mesh[i] = QUAD[i % 4];
      mesh[i].bone = uint32_t(i / 4) * 5;
   }
   memcpy(test.cpu_vertices.data, mesh, sizeof(mesh));
   Registers bones = GetRegisters(0, 0), moved_bones = bones;
   SetBone(bones, 0, -16, -16);
   SetBone(bones, 5, 16, 0);
   SetBone(moved_bones, 0, -12, -8);
   SetBone(moved_bones, 5, 16, 0);
   constexpr Quad BONES[] = {{-12, -8, {-4.f, -8.f}}, {16, 0, {}}};
   expect("bones by an address", draw(test.cpu_vertices.buffer, 12, {bones}), draw(test.cpu_vertices.buffer, 12, {moved_bones}), BONES);

   // The camera moves by the distance of two objects, that stand still: each is where the other one was, from the camera
   constexpr Quad PASSED[] = {{-16, 0, {16.f, 0.f}}, {0, 0, {16.f, 0.f}}};
   stats = expect("objects are told apart by their place in the world", draw(test.quad.buffer, 6, {GetRegisters(0, 0), GetRegisters(16, 0)}),
      draw(test.quad.buffer, 6, {GetRegisters(16, 0, 16), GetRegisters(0, 0, 16)}), PASSED);
   Report(stats.matched == 2 && stats.untransformed == 0, "both have their last frame");
   constexpr Quad APPEARED[] = {{-16, 0, {16.f, 0.f}}, {8, 16, {16.f, 0.f}}};
   stats = expect("one that appears moves with the camera", draw(test.quad.buffer, 6, {GetRegisters(0, 0)}, true),
      draw(test.quad.buffer, 6, {GetRegisters(0, 0, 16), GetRegisters(24, 16, 16)}, true), APPEARED);
   Report(stats.matched == 1 && stats.camera_only == 1, "without a last frame of its own");

   // In the uniform buffer, which the CPU has mapped: nothing uploads them
   SetOptions({.scene = test.plain.depth.image, .constants = 4});
   stats = test.Expect("constants the CPU writes where the draw reads them", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, moved ? At(2, -4) : At(0, 0));
         test.DrawQuad(commands, test.uniform); }, MOVED);
   Report(stats.matched == 1 && stats.untransformed == 0, "their transform is read where it is");
   SetOptions({.scene = test.plain.depth.image});
}

// Vertices in the GPU's memory, which the game's commands write
void TestCopiedVertices(Test& test)
{
   constexpr Quad MOVED[] = {{4, 2, {-4.f, -2.f}}}, STILL[] = {{4, 2}};
   const Buffer staging = CreateBuffer(sizeof(QUAD), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   const VkBuffer vertices = CreateGpuVertices(sizeof(QUAD));
   const auto write = [&](bool moved) {
      for (int i = 0; i < 4; i++)
      {
         Vertex vertex = QUAD[i];
         vertex.position[0] += moved ? 8 * TEXEL : 0.f;
         vertex.position[1] += moved ? 4 * TEXEL : 0.f;
         memcpy(staging.data + i * sizeof(vertex), &vertex, sizeof(vertex));
      }
   };
   const auto copy = [&](VkCommandBuffer commands) {
      constexpr VkBufferCopy WHOLE = {0, 0, sizeof(QUAD)};
      reinterpret_cast<PFN_vkCmdCopyBuffer>(GetDeviceFunction("vkCmdCopyBuffer"))(commands, staging.buffer, vertices, 1, &WHOLE);
      WaitForCopies(commands);
   };
   const Recorder draw = test.InPass(test.plain, [&](VkCommandBuffer commands) {
      test.Bind(commands, test.uniform, vertices);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); });
   MotionStats stats;
   Result result = test.Move([&](bool moved) -> Recorder { return [&, moved](VkCommandBuffer commands) {
                                                              write(moved);
                                                              copy(commands);
                                                              draw(commands);
                                                           }; }, test.plain.color.image, &stats);
   Test::ExpectVectors("vertices a copy writes each frame", result, MOVED);
   Report(stats.previous_vertices == 1, "it reads the last frame's of them");

   // Once they stay, as the ones of most meshes do after their upload, nothing is kept of them
   for (int i = 0; i < 10; i++)
      result = test.Run(draw, test.plain.color.image);
   test.Run(draw, VK_NULL_HANDLE);
   Test::ExpectVectors("vertices a copy wrote long ago", result, STILL);
   Report(Test::GetStats().previous_vertices == 0, "it needs nothing of the last frame's");

   // In a command buffer that is recorded once and submitted in each frame
   const VkCommandBuffer upload = AllocateCommands(test.pool);
   constexpr VkCommandBufferBeginInfo REUSED = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   Check(vkBeginCommandBuffer(upload, &REUSED), "vkBeginCommandBuffer");
   copy(upload);
   End(upload);
   for (int i = 0; i < 12; i++)
   {
      write(i == 11);
      test.Submit(upload);
      result = test.Run(draw, test.plain.color.image);
   }
   Test::ExpectVectors("vertices a command buffer from long ago writes", result, MOVED);
   vkFreeCommandBuffers(device, test.pool, 1, &upload);
}

void TestVertices(Test& test)
{
   test.SetObject(0, At(0, 0));
   constexpr Quad MOVED[] = {{4, 2, {-4.f, -2.f}}};
   SetOptions({.scene = test.plain.depth.image, .previous_vertices = true});
   // The game's stream: the last frame's place is written over by the next one, and the draw is at another
   const auto write = [&](uint32_t first, bool moved, bool is_list) {
      memset(test.cpu_vertices.data, 0x7F, sizeof(Vertex) * 256);
      for (uint32_t i = 0; i < (is_list ? 6u : 4u); i++)
      {
         Vertex vertex = QUAD[is_list ? INDICES[i] : i];
         vertex.position[0] += moved ? 8 * TEXEL : 0.f;
         vertex.position[1] += moved ? 4 * TEXEL : 0.f;
         memcpy(test.cpu_vertices.data + (first + i) * sizeof(vertex), &vertex, sizeof(vertex));
      }
   };
   MotionStats stats = test.Expect("vertices the CPU writes, with indices", test.plain, [&](VkCommandBuffer commands, bool moved) {
         const uint32_t first = moved ? 200 : 2;
         write(first, moved, false);
         test.Bind(commands, test.uniform, test.cpu_vertices.buffer);
         vkCmdDrawIndexed(commands, 6, 1, 0, int32_t(first), 0); }, MOVED);
   Report(stats.previous_vertices == 1, "it reads the last frame's");
   TestCopiedVertices(test);
   test.Expect("vertices the CPU writes, without indices", test.plain, [&](VkCommandBuffer commands, bool moved) {
         const uint32_t first = moved ? 9 : 2;
         write(first, moved, true);
         test.Bind(commands, test.uniform, test.cpu_vertices.buffer);
         vkCmdDraw(commands, 6, 1, first, 0); }, MOVED);

   // An offset per instance, ahead of vertices that can't start at zero (a negative base vertex), then the same one for all instances
   for (const uint32_t stride : {16u, 0u})
   {
      const VkPipeline pipeline = test.CreatePipeline({.vertex = "MotionOffsetVS", .offset_stride = stride});
      constexpr Quad OFFSET[] = {{6, 3, {-4.f, -2.f}}};
      test.Expect(stride != 0 ? "a value per instance beside a negative base vertex" : "a vertex binding without a stride", test.plain, [&](VkCommandBuffer commands, bool moved) {
            const uint32_t first = moved ? 3 : 5;
            const float offset[] = {(moved ? 12 : 4) * TEXEL, (moved ? 6 : 2) * TEXEL};
            memset(test.cpu_vertices.data, 0, 256);
            memcpy(test.cpu_vertices.data + size_t(first) * 16, offset, sizeof(offset));
            test.Bind(commands, pipeline, test.cpu_vertices.buffer);
            const VkBuffer buffers[] = {test.cpu_vertices.buffer, test.quad.buffer};
            const VkDeviceSize offsets[] = {stride != 0 ? 0 : first * 16, 0};
            vkCmdBindVertexBuffers(commands, 0, 2, buffers, offsets);
            if (stride != 0)
               vkCmdDrawIndexed(commands, 6, 1, 6, -4, first);
            else
               vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, OFFSET);
   }

   // With its stride in the commands or its own one, and a pass after the scene that draws with what is still bound
   for (const bool with_strides : {true, false})
   {
      const VkPipeline pipeline = with_strides ? test.CreatePipeline({.dynamic = {VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_DYNAMIC_STATE_CULL_MODE}}) : test.uniform;
      const Result result = test.Move(
         [&](bool moved) -> Recorder {
            return [&, moved](VkCommandBuffer commands) {
               constexpr VkDeviceSize OFFSET = 0, STRIDE = sizeof(Vertex), SECOND_QUAD = 6 * sizeof(uint16_t);
               const uint32_t first = moved ? 9 : 4;
               write(first, moved, false);
               test.BeginPass(commands, test.plain);
               test.Bind(commands, pipeline, test.cpu_vertices.buffer);
               if (with_strides)
               {
                  vkCmdBindVertexBuffers2(commands, 0, 1, &test.cpu_vertices.buffer, &OFFSET, nullptr, &STRIDE);
                  vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
               }
               vkCmdDrawIndexed(commands, 6, 1, 0, int32_t(first), 0);
               // The same vertices by other indices, which no draw of the scene has
               vkCmdBindIndexBuffer(commands, test.indices.buffer, SECOND_QUAD, VK_INDEX_TYPE_UINT16);
               vkCmdEndRendering(commands);
               test.BeginPass(commands, test.other);
               vkCmdDrawIndexed(commands, 6, 1, 0, int32_t(first) - 4, 0);
               vkCmdEndRendering(commands);
            };
         },
         test.other.color.image);
      if (with_strides)
         Test::ExpectVectors("vertices with a dynamic stride", result, MOVED);
      Test::ExpectColor(with_strides ? "the game's next pass draws with what it bound before, its stride too" : "the game's next pass draws with what it bound before", result.color, MOVED);
   }
   SetOptions({.scene = test.plain.depth.image});
}

void TestIndirect(Test& test)
{
   constexpr Quad MOVED[] = {{2, -4, {-2.f, 4.f}}};
   const Buffer arguments = CreateBuffer(256, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   constexpr VkDrawIndirectCommand PLAIN = {6, 1, 0, 0};
   constexpr VkDrawIndexedIndirectCommand INDEXED = {6, 1, 0, 0, 0};
   constexpr uint32_t COUNT = 1;
   memcpy(arguments.data, &PLAIN, sizeof(PLAIN));
   memcpy(arguments.data + 64, &INDEXED, sizeof(INDEXED));
   memcpy(arguments.data + 128, &COUNT, sizeof(COUNT));
   for (uint32_t i = 0; i < 6; i++)
      memcpy(test.cpu_vertices.data + i * sizeof(Vertex), &QUAD[INDICES[i]], sizeof(Vertex));
   const std::pair<const char*, std::function<void(VkCommandBuffer)>> cases[] = {
      {"an indirect draw", [&](VkCommandBuffer commands) { vkCmdDrawIndirect(commands, arguments.buffer, 0, 1, sizeof(PLAIN)); }},
      {"an indirect draw with indices", [&](VkCommandBuffer commands) { vkCmdDrawIndexedIndirect(commands, arguments.buffer, 64, 1, sizeof(INDEXED)); }},
      {"an indirect draw with a count", [&](VkCommandBuffer commands) { vkCmdDrawIndirectCount(commands, arguments.buffer, 0, arguments.buffer, 128, 1, sizeof(PLAIN)); }},
      {"an indirect draw with indices and a count", [&](VkCommandBuffer commands) { vkCmdDrawIndexedIndirectCount(commands, arguments.buffer, 64, arguments.buffer, 128, 1, sizeof(INDEXED)); }}};
   for (size_t i = 0; i < std::size(cases); i++)
   {
      test.Expect(cases[i].first, test.plain, [&](VkCommandBuffer commands, bool moved) {
            test.SetObject(0, moved ? At(2, -4) : At(0, 0));
            test.Bind(commands, test.uniform, i % 2 ? test.quad.buffer : test.cpu_vertices.buffer);
            cases[i].second(commands); }, MOVED);
   }
}

// One command with several draws has the vectors of each, whichever were one command in the last frame
void TestMultiDraw(Test& test)
{
   if (!CanTest(VK_EXT_MULTI_DRAW_EXTENSION_NAME, "several draws in one"))
      return;
   constexpr Quad MOVED[] = {{2, -4, {-2.f, 4.f}}};
   for (uint32_t i = 0; i < 6; i++)
      memcpy(test.cpu_vertices.data + i * sizeof(Vertex), &QUAD[INDICES[i]], sizeof(Vertex));
   for (const bool indexed : {false, true})
   {
      const auto draw = [&](VkCommandBuffer commands, bool together) {
         constexpr VkMultiDrawInfoEXT PLAIN[] = {{0, 3}, {3, 3}};
         constexpr VkMultiDrawIndexedInfoEXT INDEXED[] = {{0, 3, 0}, {3, 3, 0}};
         if (!together)
         {
            for (const uint32_t first : {0u, 3u})
            {
               if (indexed)
                  vkCmdDrawIndexed(commands, 3, 1, first, 0, 0);
               else
                  vkCmdDraw(commands, 3, 1, first, 0);
            }
         }
         else if (indexed)
            vkCmdDrawMultiIndexedEXT(commands, 2, INDEXED, 1, 0, sizeof(INDEXED[0]), nullptr);
         else
            vkCmdDrawMultiEXT(commands, 2, PLAIN, 1, 0, sizeof(PLAIN[0]));
      };
      for (const auto& [name, before, now] : {std::tuple("several draws in one", true, true), std::tuple("several draws that were one", true, false), std::tuple("several draws in one that were apart", false, true)})
      {
         test.Expect(std::string(name) + (indexed ? ", with indices" : ""), test.plain, [&](VkCommandBuffer commands, bool moved) {
               test.SetObject(0, moved ? At(2, -4) : At(0, 0));
               test.Bind(commands, test.uniform, indexed ? test.quad.buffer : test.cpu_vertices.buffer);
               draw(commands, moved ? now : before); }, MOVED);
      }
   }
   constexpr Quad AFTER[] = {{-14, 0, {}}, {16, 6, {0.f, -6.f}}};
   test.Expect("a draw after several that are all empty", test.plain, [&](VkCommandBuffer commands, bool moved) {
         constexpr VkMultiDrawInfoEXT EMPTY[] = {{0, 0}, {0, 0}};
         test.SetObject(0, At(-14, 0));
         test.SetObject(1, At(16, moved ? 6 : 0));
         test.DrawQuad(commands, test.uniform);
         test.BindSlot(commands, 1);
         vkCmdDrawMultiEXT(commands, 2, EMPTY, 1, 0, sizeof(EMPTY[0]));
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, AFTER);
}

// More than Luma keeps for the next frame: the camera's motion is all there is
void TestLarge(Test& test)
{
   constexpr VkDeviceSize LARGE = 5 << 20;
   const Buffer large = CreateBuffer(LARGE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(BINDINGS, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   const VkPipeline instanced = test.CreatePipeline({.vertex = "MotionInstancedVS", .layout = layout});
   // The object moves by 4 texels, the camera by 2
   constexpr Quad CAMERA_ONLY[] = {{6, 0, {-2.f, 0.f}}};
   MotionStats stats = test.Expect("the camera's motion for an object in a buffer above 4 MB", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, At(0, 0, 0.f, moved ? 2 : 0));
         memcpy(large.data, At(moved ? 4 : 0, 0).world, sizeof(Object::world));
         const VkDescriptorBufferInfo buffers[] = {{test.uniforms.buffer, 0, sizeof(Object)}, {large.buffer, 0, VK_WHOLE_SIZE}};
         std::array<VkWriteDescriptorSet, 2> writes;
         for (uint32_t i = 0; i < writes.size(); i++)
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1, .descriptorType = BINDINGS[i].descriptorType, .pBufferInfo = &buffers[i]};
         constexpr VkDeviceSize OFFSET = 0;
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, instanced);
         vkCmdBindVertexBuffers(commands, 0, 1, &test.quad.buffer, &OFFSET);
         vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
         vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, uint32_t(writes.size()), writes.data());
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, CAMERA_ONLY);
   Report(stats.matched == 1 && stats.uncopied == 1 && luma_motion.Refusals("more than 4 MB of a buffer") > 1, "it's counted, and told with the reason");

   // What is pushed is kept, whatever the size of the buffer next to it
   struct Pushes // MotionPlace.vert's
   {
      std::array<float, 16> camera = GetCamera(0);
      float place[2] = {};
      float time = 0.f, unused = 0.f;
      VkDeviceAddress address = 0;

      static std::array<float, 16> GetCamera(int x) { return std::to_array(At(0, 0, 0.f, x).camera); }
   };

   constexpr VkPushConstantRange PUSHES = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Pushes)};
   const VkPipelineLayout place_layout = CreatePipelineLayout({}, PUSHES);
   const VkPipeline place = test.CreatePipeline({.vertex = "MotionPlace", .vertex_entry = "main", .layout = place_layout});
   const Buffer rows = CreateBuffer(LARGE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
   const VkBufferDeviceAddressInfo rows_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = rows.buffer};
   const VkDeviceAddress rows_address = vkGetBufferDeviceAddress(device, &rows_info);

   // How far each moves, in texels
   struct Case
   {
      const char* what;
      int place, camera, pushed_camera;
      bool other_address;
      uint32_t constants; // MotionOptions::constants
      bool is_matched;
   };

   constexpr Case CASES[] = {{"a pushed place next to the address of a buffer above 4 MB", 4, 0, 0, false, 1, true},
      {"nothing but another address", 0, 0, 0, true, 1, false},
      {"the camera's motion for a camera in that buffer, next to a pushed time", 0, 4, 0, false, 0, false},
      {"a pushed place and a pushed camera next to that buffer", 2, 0, 4, false, 2, true}};
   for (const Case& tried : CASES)
   {
      SetOptions({.scene = test.plain.depth.image, .constants = tried.constants});
      const int distance = tried.place + tried.camera + tried.pushed_camera;
      const Quad quads[] = {{distance, 0, {-float(distance), 0.f}}};
      stats = test.Expect(tried.what, test.plain, [&](VkCommandBuffer commands, bool moved) {
            const std::array<float, 16> camera = Pushes::GetCamera(moved ? tried.camera : 0);
            for (size_t i = 0; i < 2; i++)
               memcpy(rows.data + i * sizeof(camera), camera.data(), sizeof(camera));
            if (tried.constants == 0)
               luma_motion.SetCamera(camera.data());
            Pushes pushes = {.camera = Pushes::GetCamera(moved ? tried.pushed_camera : 0),
               .place = {moved ? 2 * tried.place * TEXEL : 0.f},
               .time = moved && !tried.other_address ? 1.f : 0.f,
               .address = rows_address + (moved && tried.other_address ? sizeof(camera) : 0)};
            constexpr VkDeviceSize OFFSET = 0;
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, place);
            vkCmdBindVertexBuffers(commands, 0, 1, &test.quad.buffer, &OFFSET);
            vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdPushConstants(commands, place_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pushes), &pushes);
            vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, quads);
      Report(stats.uncopied == 1 && stats.matched == uint32_t(tried.is_matched), tried.is_matched ? "it has its last frame" : "it has no last frame");
   }

   SetOptions({.scene = test.plain.depth.image, .previous_vertices = true});
   stats = test.Expect("the camera's motion for vertices above 4 MB", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, At(0, 0, 0.f, moved ? 2 : 0));
         for (size_t i = 0; i < std::size(QUAD); i++)
         {
            Vertex vertex = QUAD[i];
            vertex.position[0] += moved ? 8 * TEXEL : 0.f;
            memcpy(large.data + i * sizeof(vertex), &vertex, sizeof(vertex));
         }
         test.Bind(commands, test.uniform, large.buffer);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, CAMERA_ONLY);
   Report(stats.matched == 1 && stats.previous_vertices == 0 && luma_motion.Refusals("more than 4 MB of vertices") > 1, "they are counted, and told with the reason");
   SetOptions({.scene = test.plain.depth.image});
}

// ---- Whose the vectors are ----

void TestObjects(Test& test)
{
   // Both are the same but for where they are
   constexpr Quad TWO[] = {{-14, 0, {-2.f, 0.f}}, {16, 6, {0.f, -6.f}}};
   MotionStats stats = test.Expect("two objects drawn in another order", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(moved ? 1 : 0, At(moved ? -14 : -16, 0));
         test.SetObject(moved ? 0 : 1, At(16, moved ? 6 : 0));
         test.Bind(commands, test.uniform, test.quad.buffer);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         test.BindSlot(commands, 1);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0); }, TWO);
   Report(stats.matched == 2 && stats.draws == 2, "each has its own last one");

   // Without a transform the first one drawn would have the last one's
   const VkPipeline push = test.CreatePipeline({.vertex = "MotionPushVS"});
   for (const uint32_t constants : {5u, 6u})
   {
      SetOptions({.scene = test.plain.depth.image, .constants = constants});
      stats = test.Expect(constants == 5 ? "the same with transforms that the module finds" : "and with the config's, where the module finds none", test.plain, [&](VkCommandBuffer commands, bool moved) {
            Object objects[] = {At(moved ? -14 : -16, 0), At(16, moved ? 6 : 0)};
            if (moved)
               std::swap(objects[0], objects[1]);
            test.Bind(commands, push, test.quad.buffer);
            for (const Object& object : objects)
            {
               vkCmdPushConstants(commands, test.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(object), &object);
               vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
            } }, TWO);
      Report(stats.matched == 2 && stats.untransformed == 0, "each has its own last one and its transform");
   }
   SetOptions({.scene = test.plain.depth.image});

   constexpr Quad HIDDEN[] = {{4, 0, {-4.f, 0.f}}, {-2, 0, {2.f, 0.f}}};
   test.Expect("only what is seen writes", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, At(moved ? -2 : 0, 0, -0.25f));
         test.SetObject(1, At(moved ? 4 : 0, 0));
         test.Bind(commands, test.uniform, test.quad.buffer);
         // The same with the one behind first or last
         for (const uint32_t slot : {1u, 0u, 1u})
         {
            test.BindSlot(commands, slot);
            vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         } }, HIDDEN);

   const VkPipeline cut = test.CreatePipeline({.pixel = "MotionCutPS"});
   SetOptions({.scene = test.plain.depth.image, .can_fill = true});
   const Result result = test.Move(
      [&](bool moved) {
         return test.InPass(test.plain, [&, moved](VkCommandBuffer commands) {
            test.SetObject(0, moved ? At(2, -4) : At(0, 0));
            test.DrawQuad(commands, cut);
         });
      },
      test.plain.color.image);
   constexpr Quad MOVED[] = {{2, -4, {-2.f, 4.f}}};
   Test::ExpectVectors("not what a pixel shader discards", result, MOVED, MARKER, 2);
   SetOptions({.scene = test.plain.depth.image});

   constexpr Quad FLIPPED[] = {{2, 4, {-2.f, -4.f}}};
   test.Expect("a viewport upside down", test.plain, [&](VkCommandBuffer commands, bool moved) {
         Test::SetRects(commands, true);
         test.SetObject(0, moved ? At(2, -4) : At(0, 0));
         test.DrawQuad(commands, test.uniform); }, FLIPPED);
}

void TestCameras(Test& test)
{
   // The first object is there in both frames, the second one only in the last. The camera moves both by 4 texels.
   const auto draw = [&](VkCommandBuffer commands, bool moved, bool same_camera) {
      test.SetObject(0, At(-16, 0, 0.f, moved ? 4 : 0));
      test.SetObject(1, At(12, 0, 0.f, same_camera ? 4 : 1));
      test.Bind(commands, test.uniform, test.quad.buffer);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      if (!moved)
         return;
      test.BindSlot(commands, 1);
      vkCmdDrawIndexed(commands, 9, 1, 0, 0, 0); // Its last triangle is a point
   };
   const auto move = [&](bool same_camera, MotionStats* stats) {
      const auto scene = [&](bool moved) { return test.InPass(test.plain, [&, moved](VkCommandBuffer commands) { draw(commands, moved, same_camera); }); };
      const Result result = test.Move(scene, test.plain.color.image);
      // Its stats: in the frame after it the second one isn't new
      test.Run(scene(false), VK_NULL_HANDLE);
      test.Run(scene(true), VK_NULL_HANDLE);
      test.Run(scene(false), VK_NULL_HANDLE);
      *stats = Test::GetStats();
      return result;
   };
   constexpr Quad BOTH[] = {{-12, 0, {-4.f, 0.f}}, {16, 0, {-4.f, 0.f}}};
   MotionStats stats;
   Result result = move(true, &stats);
   Test::ExpectVectors("a new object moves with the camera", result, BOTH);
   Report(stats.camera_only == 1 && stats.matched == 1, "it's counted");
   Report(std::abs(result.scene.reprojection[3] + 8 * TEXEL) < 1e-6f && result.scene.reprojection[0] == 1.f, "the scene has the camera's motion for the fill");
   constexpr Quad FIRST[] = {{-12, 0, {-4.f, 0.f}}, {13, 0, {}}};
   Test::ExpectVectors("a new object of another camera has none", move(false, &stats), FIRST);
   Report(stats.other_camera == 1, "it's counted");
   SetOptions({.scene = test.plain.depth.image, .rounded_cameras = true});
   constexpr Quad CLOSE[] = {{-12, 0, {-4.f, 0.f}}, {13, 0, {-4.f, 0.f}}};
   Test::ExpectVectors("unless the game takes it for the same", move(false, &stats), CLOSE);
   Report(stats.camera_only == 1 && stats.other_camera == 0, "it's counted");
   SetOptions({.scene = test.plain.depth.image, .can_fill = true, .frame_camera_only = true});
   result = move(false, &stats);
   Test::ExpectVectors("nor does it write with frame_camera_only", result, std::span(FIRST).first(1), MARKER);
   Report(stats.rejected[OtherCamera] == 1, "it's counted");

   // The draws have none that Luma can read: the game tells it, before or in the scene
   SetOptions({.scene = test.plain.depth.image, .constants = 0});
   for (const bool in_scene : {false, true})
   {
      const auto scene = [&](bool moved) -> Recorder {
         const Recorder pass = test.InPass(test.plain, [&, moved](VkCommandBuffer commands) {
            if (in_scene)
               luma_motion.SetCamera(At(0, 0, 0.f, moved ? 4 : 0).camera);
            draw(commands, moved, true);
         });
         return [=](VkCommandBuffer commands) {
            if (!in_scene)
               luma_motion.SetCamera(At(0, 0, 0.f, moved ? 4 : 0).camera);
            pass(commands);
         };
      };
      Test::ExpectVectors(in_scene ? "a camera the game sets in the scene" : "a camera the game sets before the scene", test.Move(scene, test.plain.color.image, &stats), BOTH);
   }
   Report(stats.untransformed == 2, "objects without a transform are counted");
   SetOptions({.scene = test.plain.depth.image});
}

void TestJitter(Test& test)
{
   constexpr Quad MOVED[] = {{2 + 3, -4 + 2, {-2.f, 4.f}}};
   SetOptions({.scene = test.plain.depth.image, .jitter = {3.f, 2.f}});
   for (const bool fixed : {false, true})
   {
      const VkPipeline pipeline = fixed ? test.CreatePipeline({.fixed_rects = true}) : test.uniform;
      MotionStats stats;
      const Result result = test.Move(
         [&](bool moved) {
            return test.InPass(test.plain, [&, moved](VkCommandBuffer commands) {
               test.SetObject(0, moved ? At(2, -4) : At(0, 0));
               test.DrawQuad(commands, pipeline);
            });
         },
         test.plain.color.image, &stats);
      const std::string name = fixed ? " of a pipeline with its own viewport" : "";
      Test::ExpectVectors("the jitter isn't in the vectors" + name, result, MOVED);
      Test::ExpectColor("it's in the game's image" + name, result.color, MOVED);
      Report(stats.jittered == 1 && result.scene.jitter[0] == 3.f && result.scene.jitter[1] == 2.f && result.scene.jitter_ndc[0] == 6 * TEXEL && result.scene.jitter_ndc[1] == 4 * TEXEL,
         "the scene has it" + name);
   }
   const VkPipeline untested = test.CreatePipeline({.depth_test = false});
   const auto draw = [&](VkPipeline pipeline) {
      return test.InPass(test.plain, [&test, pipeline](VkCommandBuffer commands) {
         test.SetObject(0, At(0, 0));
         test.DrawQuad(commands, pipeline);
      });
   };
   constexpr Quad CENTER[] = {{}}, JITTERED[] = {{3, 2}};
   Test::ExpectColor("a draw without a depth test has none", test.Run(draw(untested), test.plain.color.image).color, CENTER);
   SetOptions({.scene = test.plain.depth.image, .pass = 1, .jitter = {3.f, 2.f}});
   const Result result = test.Run(draw(test.uniform), test.plain.color.image);
   Test::ExpectColor("a pass that is only jittered", result.color, JITTERED);
   Report(!result.has_scene, "it has no motion vectors");
   // Beside the scene, at half its size
   const PassOptions small = CreateSmallPass();
   SetOptions({.scene = test.plain.depth.image, .jitter = {4.f, 2.f}});
   test.Run([&](VkCommandBuffer commands) {
      draw(test.uniform)(commands);
      SetOptions({.scene = small.depth.image, .pass = 1, .jitter = {4.f, 2.f}});
      test.BeginPass(commands, small);
      test.DrawQuad(commands, test.uniform);
      vkCmdEndRendering(commands);
      Transition(commands, small.color.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      CopyToBuffer(commands, small.color.image, SIZE / 2, SIZE / 2, test.readback, 0);
   },
      VK_NULL_HANDLE);
   int wrong = 0;
   for (int i = 0; i < SIZE * SIZE / 4; i++)
   {
      const int x = i % (SIZE / 2) - SIZE / 4 - 2, y = i / (SIZE / 2) - SIZE / 4 - 1;
      const bool covered = x >= -SIZE / 16 && x < SIZE / 16 && y >= -SIZE / 16 && y < SIZE / 16;
      wrong += reinterpret_cast<const float*>(test.readback.data)[i] != (covered ? 0.5f : 0.f);
   }
   Report(wrong == 0, "a pass of half the size has half the jitter", std::to_string(wrong) + " texels are wrong");
   SetOptions({.scene = VK_NULL_HANDLE, .jitter = {3.f, 2.f}});
   Test::ExpectColor("a pass that isn't the scene's has none", test.Run(draw(test.uniform), test.plain.color.image).color, CENTER);
   SetOptions({.scene = test.plain.depth.image});
}

// Targets that Luma makes larger than the game asked: its rects are in the game's size, the vectors in the real one
void TestScaled(Test& test)
{
   constexpr int GAME_SIZE = 40; // Of Motion.cpp's rule
   const PassOptions pass = {.color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, GAME_SIZE),
      .depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, GAME_SIZE),
      .size = GAME_SIZE};
   constexpr Quad MOVED[] = {{2 + 3, -4 + 2, {-2.f, 4.f}}};
   SetOptions({.scene = pass.depth.image, .jitter = {3.f, 2.f}});
   for (const bool fixed : {false, true})
   {
      const VkPipeline pipeline = fixed ? test.CreatePipeline({.fixed_rects = true, .size = GAME_SIZE}) : test.uniform;
      const Result result = test.Move(
         [&](bool moved) {
            return test.InPass(pass, [&, moved](VkCommandBuffer commands) {
               test.SetObject(0, moved ? At(2, -4) : At(0, 0));
               test.DrawQuad(commands, pipeline);
            });
         },
         VK_NULL_HANDLE);
      const std::string name = fixed ? " of a pipeline with its own viewport" : "";
      Report(result.scene.width == SIZE && result.scene.height == SIZE, "the vectors have the scaled target's size" + name, std::to_string(result.scene.width));
      Test::ExpectVectors("the vectors of a scaled target" + name, result, MOVED);
   }
   SetOptions({.scene = test.plain.depth.image});
}

// ---- Frames ----

// Alpha blended draws have their own vectors, blended by their alpha: nothing at 0.4 of it, all at 0.6
void TestBlended(Test& test)
{
   const VkImage scene = test.plain.depth.image;
   constexpr VkBlendFactor OVER = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
   const VkPipeline dense = test.CreatePipeline({.pixel = "MotionDensePS", .depth_write = false, .blend = OVER});
   const VkPipeline half = test.CreatePipeline({.pixel = "MotionHalfPS", .depth_write = false, .blend = OVER});

   struct Drawn
   {
      VkPipeline pipeline;
      std::array<int, 2> from, to;
      float z = 0.f;
   };

   const auto draw = [&](std::span<const Drawn> draws) {
      return [&test, draws](VkCommandBuffer commands, bool moved) {
         for (uint32_t i = 0; i < draws.size(); i++)
         {
            const std::array<int, 2>& place = moved ? draws[i].to : draws[i].from;
            test.SetObject(i, At(place[0], place[1], draws[i].z));
            test.Bind(commands, draws[i].pipeline, test.quad.buffer);
            test.BindSlot(commands, i);
            vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         }
      };
   };
   SetOptions({.scene = scene});
   constexpr Quad MOVED[] = {{2, -4, {-2.f, 4.f}}};
   const Drawn alone[] = {{dense, {0, 0}, {2, -4}}};
   test.Expect("blended: a dense one's own motion", test.plain, draw(alone), MOVED);
   const Drawn over[] = {{test.uniform, {0, 0}, {2, -4}}, {half, {-2, 0}, {2, -4}, -0.25f}, {half, {-16, 0}, {-16, 2}}};
   constexpr Quad OVER_ALL[] = {{2, -4, {-3.f, 4.f}}, {-16, 2, {0.f, -1.f}}};
   test.Expect("blended: half of its motion and half of what's behind it", test.plain, draw(over), OVER_ALL);
   const Drawn behind[] = {{dense, {-2, 0}, {2, -4}}, {test.uniform, {0, 0}, {2, -4}, -0.25f}};
   test.Expect("blended: not where the scene is in front", test.plain, draw(behind), MOVED);
   const VkPipeline written = test.CreatePipeline({.pixel = "MotionDensePS", .blend = OVER});
   const Drawn writing[] = {{test.uniform, {-2, 0}, {2, -4}}, {written, {0, 0}, {2, -4}, -0.25f}};
   test.Expect("blended: one that writes its depth", test.plain, draw(writing), MOVED);
   const VkPipeline varying = test.CreatePipeline({.vertex = "MotionVaryingVS", .pixel = "MotionVaryingPS", .depth_write = false, .blend = OVER});
   const Drawn varied[] = {{varying, {0, 0}, {2, -4}}};
   constexpr Quad HALVED[] = {{2, -4, {-1.f, 2.f}}};
   test.Expect("blended: an alpha from the vertex shader", test.plain, draw(varied), HALVED);
   const VkPipeline thin = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = OVER});
   const Drawn faint[] = {{thin, {0, 0}, {2, -4}}};
   test.Expect("blended: nothing of a faint one", test.plain, draw(faint), {});
   const VkPipeline added = test.CreatePipeline({.pixel = "MotionDensePS", .depth_write = false, .blend = VK_BLEND_FACTOR_ONE});
   const Drawn adding[] = {{added, {0, 0}, {2, -4}}};
   Report(test.Expect("blended: nothing of one that adds", test.plain, draw(adding), {}).rejected[Blend] == 1, "it's counted as one");

   // Opaque ones by the same rules
   const VkPipeline decal = test.CreatePipeline({.pixel = "MotionCutPS", .depth_write = false});
   const Drawn cut[] = {{decal, {0, 0}, {2, -4}}};
   const Result decals = test.Move([&](bool moved) { return test.InPass(test.plain, [&, moved](VkCommandBuffer commands) { draw(cut)(commands, moved); }); }, VK_NULL_HANDLE);
   Test::ExpectVectors("an opaque draw that leaves no depth, but where it discards", decals, MOVED, 0.f, 2);
   const VkPipeline colorless = test.CreatePipeline({.color_mask = 0});
   const Drawn unseen[] = {{colorless, {0, 0}, {2, -4}}};
   Report(test.Expect("nothing of a draw that writes no color", test.plain, draw(unseen), {}).rejected[Blend] == 1, "it's counted as one too");

   // Its depth is half of the vertex shader's: only its own code finds it again
   const VkPipeline own_depth = test.CreatePipeline({.pixel = "MotionDepthPS"});
   const Drawn deep[] = {{own_depth, {0, 0}, {2, -4}}};
   test.Expect("an opaque draw whose pixel shader writes the depth", test.plain, draw(deep), MOVED);

   SetOptions({.scene = scene, .excludes_blended = true});
   const Drawn excluded[] = {{test.uniform, {-2, 0}, {2, -4}}, {dense, {0, 0}, {2, -4}, -0.25f}};
   constexpr Quad FLOOR[] = {{2, -4, {-4.f, 4.f}}};
   Report(test.Expect("blended: what's behind an excluded pixel shader", test.plain, draw(excluded), FLOOR).rejected[Blend] == 1, "it's counted as well");

   // The texels no draw wrote have their marker until the fill, which has to come first
   constexpr VkImageUsageFlags COLOR_USAGE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, DEPTH_USAGE = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
   PassOptions plain = {.color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, COLOR_USAGE), .depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_USAGE)};
   PassOptions baked = {.pass = test.baked.pass, .color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, COLOR_USAGE), .depth = CreateTarget(DEPTH_STENCIL, VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_USAGE)}; // As the fill reads it
   const VkImageView views[] = {baked.color.view, baked.depth.view};
   baked.framebuffer = CreateFramebuffer(baked.pass, SIZE, SIZE, views);
   for (const PassOptions* pass : {&plain, &baked})
   {
      const VkPipeline floor = test.CreatePipeline({.pass = pass->pass});
      const VkPipeline smoke = test.CreatePipeline({.pixel = "MotionHalfPS", .pass = pass->pass, .depth_write = false, .blend = OVER});
      SetOptions({.scene = pass->depth.image, .can_fill = true, .fills_before_blend = true});
      const Drawn filled[] = {{floor, {0, 0}, {2, -4}}, {smoke, {-2, 0}, {2, -4}, -0.25f}, {smoke, {-16, 0}, {-16, 2}}, {floor, {16, 0}, {16, 2}}};
      constexpr Quad FILLED[] = {{2, -4, {-3.f, 4.f}}, {-16, 2, {1.5f, 0.5f}}, {16, 2, {0.f, -2.f}}};
      const auto run = [&](bool moved) { return test.InPass(*pass, [&, moved](VkCommandBuffer commands) { draw(filled)(commands, moved); }); };
      // The fill's shader is compiled in the background
      for (const uint64_t start = GetTickCount64(); luma_motion.Fills() == 0 && GetTickCount64() - start < 10'000;)
         test.Run(run(false), VK_NULL_HANDLE);
      const Result result = test.Move(run, VK_NULL_HANDLE);
      luma_motion.Fills();
      test.Run(run(true), VK_NULL_HANDLE);
      const uint32_t count = luma_motion.Fills();
      const std::string where = pass->pass ? " in a render pass" : "";
      Test::ExpectVectors("blended: over the camera's motion" + where, result, FILLED, 3.f * TEXEL);
      Report(count == 1, "one fill for a frame" + where, std::to_string(count));
   }
   SetOptions({.scene = scene});
}

// The masks of the texels from column `left` to `right`, in the rows of the quads (8 texels around the center)
struct MaskArea
{
   int left = 0, right = 0; // From the center
   std::array<uint8_t, 2> value = {};
};

void TestMasks(Test& test)
{
   const VkImage scene = test.plain.depth.image;
   const VkPipeline glass = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA});
   const VkPipeline glow = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = VK_BLEND_FACTOR_ONE});
   const VkPipeline untested = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_test = false, .depth_write = false, .blend = VK_BLEND_FACTOR_ONE});
   const VkPipeline solid = test.CreatePipeline({.pixel = "MotionGlassPS", .blend = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA});
   const VkPipeline thin = test.CreatePipeline({.pixel = "MotionNoAlphaPS", .depth_write = false, .blend = VK_BLEND_FACTOR_ONE});
   // 3 / (1 + 3) of the strongest channel, times the alpha
   constexpr std::array<uint8_t, 2> ALPHA = {64, 64}, ADDITIVE = {48, 0};

   struct Drawn
   {
      VkPipeline pipeline;
      int x;
      float z;
   };

   const PassOptions* pass = &test.plain;
   const auto run = [&](std::span<const Drawn> draws, uint32_t masks, MotionStats* stats) {
      const Recorder recorder = test.InPass(*pass, [&, draws](VkCommandBuffer commands) {
         for (uint32_t i = 0; i < draws.size(); i++)
         {
            test.SetObject(i, At(draws[i].x, 0, draws[i].z));
            vkCmdSetDepthCompareOp(commands, VK_COMPARE_OP_LESS); // For a pipeline that has it dynamic
            test.Bind(commands, draws[i].pipeline, test.quad.buffer);
            test.BindSlot(commands, i);
            vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         }
      });
      Result result;
      const uint64_t start = GetTickCount64();
      do
      {
         result = test.Run(recorder, pass->color.image);
         test.Run(recorder, VK_NULL_HANDLE);
         *stats = Test::GetStats();
      } while ((stats->reactive < masks || stats->rejected[Create] != 0) && GetTickCount64() - start < 5'000);
      return result;
   };
   const auto expect = [&](const std::string& what, std::span<const Drawn> draws, uint32_t masks, std::span<const MaskArea> areas) {
      MotionStats stats;
      const Result result = run(draws, masks, &stats);
      int wrong = 0;
      std::string first;
      for (int i = 0; i < SIZE * SIZE && !result.masks.empty(); i++)
      {
         const int x = i % SIZE - SIZE / 2, y = i / SIZE - SIZE / 2;
         std::array<uint8_t, 2> wanted = {};
         for (const MaskArea& area : areas)
         {
            if (x >= area.left && x < area.right && y >= -SIZE / 8 && y < SIZE / 8)
               wanted = area.value;
         }
         const std::array<uint8_t, 2>& found = result.masks[size_t(i)];
         if (std::abs(found[0] - wanted[0]) > 1 || std::abs(found[1] - wanted[1]) > 1)
         {
            if (wrong++ == 0)
               first = std::to_string(found[0]) + ", " + std::to_string(found[1]) + " instead of " + std::to_string(wanted[0]) + ", " + std::to_string(wanted[1]) + " at " + std::to_string(x) + ", " + std::to_string(y);
         }
      }
      Report(result.scene.has_targets && !result.masks.empty() && wrong == 0 && stats.reactive == masks, what,
         result.masks.empty() ? "no masks" : std::to_string(stats.reactive) + " draws, " + std::to_string(wrong) + " texels are wrong, the first one " + first);
      return result;
   };
   SetOptions({.scene = scene, .masks = true, .excludes_blended = true});
   constexpr int HALF_QUAD = SIZE / 8;
   const Drawn covered[] = {{test.uniform, 0, 0.f}, {glass, 0, -0.25f}};
   constexpr MaskArea WHOLE[] = {{-HALF_QUAD, HALF_QUAD, ALPHA}};
   const Result over = expect("masks: an alpha blended draw writes its alpha to both", covered, 1, WHOLE);
   constexpr Quad STILL[] = {{}};
   Test::ExpectVectors("and no motion vectors", over, STILL);
   Report(!over.color.empty() && over.color[SIZE * SIZE / 2 + SIZE / 2] == 3.f * 0.25f + 0.5f * 0.75f, "the game's image has it once");
   const Drawn added[] = {{glow, 0, 0.f}};
   constexpr MaskArea ADDED[] = {{-HALF_QUAD, HALF_QUAD, ADDITIVE}};
   expect("masks: one that only adds writes how bright it is, tonemapped", added, 1, ADDED);
   const Drawn both[] = {{glass, 0, 0.f}, {glow, 4, 0.f}, {glass, 0, 0.f}};
   constexpr MaskArea BOTH[] = {{HALF_QUAD, HALF_QUAD + 4, ADDITIVE}, {-HALF_QUAD, HALF_QUAD, ALPHA}};
   expect("masks: the strongest one of those over each other", both, 3, BOTH);
   const Drawn behind[] = {{glass, 4, 0.f}, {test.uniform, 0, -0.25f}};
   constexpr MaskArea BEHIND[] = {{HALF_QUAD, HALF_QUAD + 4, ALPHA}};
   expect("masks: none where the scene is in front", behind, 1, BEHIND);
   const Drawn opaque[] = {{test.uniform, 0, 0.f}, {untested, 8, 0.f}};
   expect("masks: none of opaque draws and those without a depth test, and nothing left of the last frame", opaque, 0, {});
   SetOptions({.scene = scene});
   const VkPipeline near_scene = test.CreatePipeline({.depth_bias = -1000.f});
   constexpr Quad MOVED[] = {{4, 2, {-4.f, -2.f}}};
   test.Expect("motion vectors of a draw with a depth bias", test.plain, [&](VkCommandBuffer commands, bool moved) {
         test.SetObject(0, moved ? At(4, 2) : At(0, 0));
         test.DrawQuad(commands, near_scene); }, MOVED);
   // The first frame has no last one of a draw: only its camera's motion
   SetOptions({.scene = scene, .masks = true, .masks_unmatched = true});
   const Drawn moving[] = {{solid, 0, 0.f}, {glass, 0, -0.25f}};
   MotionStats stats;
   run(moving, 0, &stats);
   expect("masks: none of alpha blended draws with their own motion", moving, 0, {});
   for (const uint32_t indices : {3u, 6u})
   {
      const Recorder jump = test.InPass(test.plain, [&, indices](VkCommandBuffer commands) {
         // Another count of indices than the last frame's draw had: it isn't the same object
         test.SetObject(0, At(0, 0));
         test.Bind(commands, glass, test.quad.buffer);
         vkCmdDrawIndexed(commands, indices, 1, 0, 0, 0);
      });
      const Result result = test.Run(jump, VK_NULL_HANDLE);
      constexpr size_t INSIDE = (SIZE / 2 - 4) * SIZE + SIZE / 2 + 4; // Both triangles or the first one
      Report(!result.masks.empty() && std::abs(result.masks[INSIDE][0] - ALPHA[0]) <= 1, "masks: one of an alpha blended draw without a last frame", result.masks.empty() ? "no masks" : std::to_string(result.masks[INSIDE][0]));
   }
   SetOptions({.scene = scene, .masks = true, .masks_unmatched = true, .unmasked_depth_writes = true});
   const Recorder jump = test.InPass(test.plain, [&](VkCommandBuffer commands) {
      test.SetObject(0, At(0, 0));
      test.Bind(commands, solid, test.quad.buffer);
      vkCmdDrawIndexed(commands, 9, 1, 0, 0, 0);
   });
   test.Run(jump, VK_NULL_HANDLE);
   test.Run(test.InPass(test.plain, [](VkCommandBuffer) {}), VK_NULL_HANDLE);
   stats = Test::GetStats();
   Report(stats.draws == 1 && stats.matched == 0 && stats.reactive == 0, "masks: none of an unmatched one that writes its depth, with unmasked_depth_writes");

   SetOptions({.scene = scene, .masks = true, .excludes_blended = true});
   const Drawn without_alpha[] = {{thin, 0, 0.f}};
   expect("masks: none of a shader that writes no alpha", without_alpha, 0, {});

   // The options
   constexpr VkBlendFactor ONE = VK_BLEND_FACTOR_ONE, OVER = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
   constexpr std::array<uint8_t, 2> BRIGHT = {191, 0}, COVERING = {191, 64};
   constexpr MaskArea WHOLE_BRIGHT[] = {{-HALF_QUAD, HALF_QUAD, BRIGHT}}, WHOLE_COVERING[] = {{-HALF_QUAD, HALF_QUAD, COVERING}};
   const VkPipeline light = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = ONE, .blend_source = ONE});
   const VkPipeline lit = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = ONE, .blend_source = ONE, .stencil_test = true});
   const Drawn lights[] = {{light, 0, 0.f}, {lit, 16, 0.f}};
   SetOptions({.scene = scene, .masks = true});
   expect("masks: none of draws blended ONE / ONE", lights, 0, {});
   SetOptions({.scene = scene, .masks = true, .masks_added = true});
   expect("masks: with additive_one_mask how bright they are, but of those that test the stencil", lights, 1, WHOLE_BRIGHT);
   const VkPipeline written = test.CreatePipeline({.pixel = "MotionGlassPS", .blend = ONE});
   const Drawn writes[] = {{glow, 0, 0.f}, {written, 16, 0.f}};
   const VkPipeline dynamic = test.CreatePipeline({.pixel = "MotionGlassPS", .compare = VK_COMPARE_OP_NEVER, .blend = ONE, .dynamic = {VK_DYNAMIC_STATE_DEPTH_COMPARE_OP}});
   // Towards the camera: without the bias its masks would be behind what it wrote
   const VkPipeline biased = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_bias = -1000.f, .blend = ONE});
   const Drawn own_depth[] = {{written, -16, 0.f}, {dynamic, 0, 0.f}, {biased, 16, 0.f}};
   constexpr MaskArea OWN_DEPTH[] = {{-16 - HALF_QUAD, 16 + HALF_QUAD, ADDITIVE}};
   SetOptions({.scene = scene, .masks = true});
   expect("masks: those of draws that write their depth: with a fixed test, a dynamic one and a depth bias", own_depth, 3, OWN_DEPTH);
   SetOptions({.scene = scene, .masks = true, .unmasked_depth_writes = true});
   expect("masks: with unmasked_depth_writes none of draws that write their depth", writes, 1, ADDED);
   SetOptions({.scene = scene, .masks = true, .mask_patch = 4}); // MaskPremultiplied
   expect("masks: the one the game chooses, by the blend and the depth", writes, 1, WHOLE_COVERING);
   SetOptions({.scene = scene, .masks = true, .mask_patch = 5}); // Blended
   expect("masks: not by a patch that writes none", added, 0, {});
   SetOptions({.scene = scene, .masks = true, .mask_patch = 7}); // Game0
   expect("masks: with the game's own patch", added, 1, WHOLE_BRIGHT);
   const auto refuse = [&](const char* reason, std::span<const Drawn> draws) {
      const uint64_t start = GetTickCount64();
      while (luma_motion.Refusals(reason) == 0 && GetTickCount64() - start < 5'000)
         run(draws, 0, &stats);
      Report(luma_motion.Refusals(reason) == 1 && stats.reactive == 0, std::string("masks: refused, ") + reason);
   };
   SetOptions({.scene = scene, .masks = true, .mask_patch = 8}); // Game1
   refuse("the test refuses its patch", added);
   const auto create_deep = [&] { return test.CreatePipeline({.pixel = "MotionDepthPS", .depth_write = false, .blend = ONE}); };
   const Drawn deep[] = {{create_deep(), 0, 0.f}}, deep_too[] = {{create_deep(), 0, 0.f}};
   SetOptions({.scene = scene, .masks = true});
   refuse("its pixel shader writes the depth", deep);
   SetOptions({.scene = scene, .masks = true, .mask_targets_only = false});
   constexpr MaskArea DEEP[] = {{-HALF_QUAD, HALF_QUAD, {43, 0}}}; // 0.5 / 1.5 * 0.5
   expect("masks: one of a pixel shader that writes the depth, without mask_targets_only", deep_too, 1, DEEP);

   // Luma's file in place of the pixel shader: 0.75 for an alpha of 0.25
   const Drawn replaced[] = {{test.CreatePipeline({.pixel = "MotionReplacedPS", .depth_write = false, .blend = OVER}), 0, 0.f}};
   constexpr MaskArea OF_FILE[] = {{-HALF_QUAD, HALF_QUAD, {191, 191}}};
   SetOptions({.scene = scene, .masks = true, .excludes_blended = true});
   expect("masks: from the game's code of a replaced pixel shader", replaced, 1, WHOLE);
   SetOptions({.scene = scene, .masks = true, .patches_files = true, .excludes_blended = true});
   expect("masks: from its file, for a shader the game says", replaced, 1, OF_FILE);
   const Drawn reading[] = {{test.CreatePipeline({.pixel = "MotionLumaPS", .depth_write = false, .blend = OVER}), 0, 0.f}};
   expect("masks: from the game's code for a file that reads Luma's cbuffers", reading, 1, WHOLE);
   Report(luma_motion.Refusals("reads Luma's cbuffers or textures") > 0, "it's told");

   SetOptions({.scene = scene, .pass = 3, .masks = true}); // Unmasked
   const Drawn second[] = {{test.uniform, 0, 0.f}, {glow, 0, -0.25f}};
   const Result unmasked = expect("masks: none in a pass for the motion vectors alone", second, 0, {});
   Test::ExpectVectors("which it has", unmasked, STILL);

   // The masks alone, of a game with its own motion vectors
   luma_motion.Release();
   SetOptions({.scene = scene, .masks_only = true, .masks = true});
   const VkPipeline cover = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = OVER, .blend_source = ONE});
   const Drawn hidden[] = {{glass, 4, 0.f}, {cover, 20, 0.f}, {test.uniform, 0, -0.25f}, {untested, -4, 0.f}};
   constexpr MaskArea HIDDEN[] = {{HALF_QUAD, HALF_QUAD + 4, ALPHA}, {20 - HALF_QUAD, 20 + HALF_QUAD, COVERING}, {-4 - HALF_QUAD, HALF_QUAD - 4, ADDITIVE}};
   const Result alone = expect("the masks alone, behind the scene and without a depth test", hidden, 3, HIDDEN);
   Report(alone.has_scene && !alone.scene.image && Test::GetStats().draws == 0, "it has no motion vectors");
   const PassOptions flat = {.color = test.plain.color};
   const PipelineOptions without_depth = {.pixel = "MotionGlassPS", .depth_test = false, .depth_write = false, .blend = OVER, .has_depth = false};
   const Drawn drawn_flat[] = {{test.CreatePipeline(without_depth), 0, 0.f}};
   pass = &flat;
   SetOptions({.scene = flat.color.image, .masks_only = true, .masks = true});
   expect("the masks alone, in a pass without a depth", drawn_flat, 1, WHOLE);
   pass = &test.plain;

   SetOptions({.scene = scene});
   const Result off = run(covered, 0, &stats);
   Report(off.has_scene && off.scene.masks == VK_NULL_HANDLE && !off.scene.has_targets && stats.reactive == 0, "without an upscaler that reads them there are no masks");
}

void TestFrames(Test& test)
{
   const auto draw = [&](bool moved, bool load = false, uint32_t slot = 0) {
      PassOptions pass = test.plain;
      pass.load = load;
      return test.InPass(pass, [&test, moved, slot](VkCommandBuffer commands) {
         test.SetObject(slot, At(slot == 0 ? -16 : 16, moved ? 2 : 0));
         test.Bind(commands, test.uniform, test.quad.buffer);
         test.BindSlot(commands, slot);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      });
   };
   constexpr Quad BOTH[] = {{-16, 2, {0.f, -2.f}}, {16, 2, {0.f, -2.f}}};
   const auto both = [&](bool moved) -> Recorder {
      return [=](VkCommandBuffer commands) {
         draw(moved)(commands);
         draw(moved, true, 1)(commands);
      };
   };
   Test::ExpectVectors("a scene of two passes", test.Move(both, test.plain.color.image), BOTH);
   const auto second_view = [&](bool moved) -> Recorder {
      return [=](VkCommandBuffer commands) {
         draw(moved)(commands);
         luma_motion.RestartView();
         draw(moved, false, 1)(commands);
      };
   };
   Test::ExpectVectors("only a restarted view's", test.Move(second_view, test.plain.color.image), std::span(BOTH).last(1));
   const PassOptions small = CreateSmallPass();
   const auto larger_view = [&](bool moved) -> Recorder {
      return [&, moved](VkCommandBuffer commands) {
         SetOptions({.scene = small.depth.image});
         test.BeginPass(commands, small);
         test.SetObject(2, At(0, 0));
         test.Bind(commands, test.uniform, test.quad.buffer);
         test.BindSlot(commands, 2);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         vkCmdEndRendering(commands);
         luma_motion.RestartView();
         SetOptions({.scene = test.plain.depth.image});
         draw(moved, false, 1)(commands);
      };
   };
   Test::ExpectVectors("a restarted view of another size", test.Move(larger_view, test.plain.color.image), std::span(BOTH).last(1));

   // The second pass of a frame gets no vectors: the next frame must not take its object's last place from it
   const auto refuse_framebuffer = reinterpret_cast<PresentLayerRefuseFramebuffer>(GetProcAddress(GetModuleHandleW(L"PresentLayer.dll"), "RefuseFramebuffer"));
   if (!refuse_framebuffer)
      Fail("PresentLayer.dll's RefuseFramebuffer", 0);
   const auto two_at = [&](int y, bool refused) -> Recorder {
      return [&, y, refused](VkCommandBuffer commands) {
         draw(false)(commands);
         if (refused)
            refuse_framebuffer();
         PassOptions pass = test.plain;
         pass.load = true;
         test.BeginPass(commands, pass);
         test.SetObject(1, At(16, y));
         test.Bind(commands, test.uniform, test.quad.buffer);
         test.BindSlot(commands, 1);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         vkCmdEndRendering(commands);
      };
   };
   test.Move([&](bool) { return two_at(0, false); }, VK_NULL_HANDLE);
   test.Run(two_at(2, true), VK_NULL_HANDLE);
   Report(luma_motion.Refusals("refused its framebuffer") == 1, "a pass without a framebuffer is told");
   Test::ExpectVectors("the frame after it", test.Run(two_at(4, false), VK_NULL_HANDLE), {});

   test.Move([&](bool) { return draw(false); }, VK_NULL_HANDLE);
   for (int i = 0; i < 4; i++)
      luma_motion.EndFrame(true);
   Result result = test.Run(draw(true), VK_NULL_HANDLE);
   Test::ExpectVectors("a frame long after the last one starts anew", result, {});
   luma_motion.Release();
   result = test.Run(draw(false), VK_NULL_HANDLE);
   Test::ExpectVectors("so does one after a release", result, {});
   result = test.Run(draw(true), VK_NULL_HANDLE);
   Test::ExpectVectors("and the next one has its last one", result, std::span(BOTH).first(1));
   Report(luma_motion.HistoryBytes() > 0, "the copies are counted");
   const auto off = [&] {
      luma_motion.EndFrame(false);
      Begin(test.frame_commands);
      draw(false)(test.frame_commands);
      MotionScene scene;
      const bool has_scene = luma_motion.EndScene(&scene);
      End(test.frame_commands);
      test.Submit(test.frame_commands);
      return !has_scene;
   };
   Report(off(), "a frame while they are off has none");

   // Two threads record passes of the same scenes, which go to the queue as they were recorded or not
   test.Move([&](bool) { return draw(false); }, VK_NULL_HANDLE);

   struct Thread
   {
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer commands = VK_NULL_HANDLE;
   };

   std::array<Thread, 2> recorders;
   for (Thread& recorder : recorders)
   {
      recorder.pool = CreateCommandPool(test.family);
      recorder.commands = AllocateCommands(recorder.pool);
   }
   const auto record = [&](Thread& recorder, uint32_t slot) {
      Begin(recorder.commands);
      for (int pass = 0; pass < 8; pass++)
         draw(false, false, slot)(recorder.commands);
      End(recorder.commands);
   };
   const auto submit = [&](bool swapped) {
      const VkCommandBuffer both_commands[] = {recorders[swapped].commands, recorders[!swapped].commands};
      const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 2, .pCommandBuffers = both_commands};
      Check(vkQueueSubmit(test.queue, 1, &info, test.fence), "vkQueueSubmit");
      WaitAndReset(test.fence);
      MotionScene scene;
      return luma_motion.EndScene(&scene);
   };
   bool complete = true;
   for (int i = 0; i < 20; i++)
   {
      luma_motion.EndFrame(true);
      std::thread first([&] { record(recorders[0], 0); }), second([&] { record(recorders[1], 1); });
      first.join();
      second.join();
      complete &= submit(false);
      complete &= i < 2 || Test::GetStats().draws == 16;
   }
   Report(complete, "two threads record a scene");
   luma_motion.EndFrame(true);
   record(recorders[0], 0);
   record(recorders[1], 1);
   submit(true);
   Report(luma_motion.Refusals("in another order") > 0, "passes submitted in another order are told");
}

// ---- What gets none ----

void ExpectRefusal(const Test& test, const std::string& reason, const Recorder& scene, VkImage color, VkCommandBufferUsageFlags usage = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)
{
   const uint32_t before = luma_motion.Refusals(reason.c_str());
   const uint64_t start = GetTickCount64();
   Result result;
   // Some are only known once a job made the pipeline, or Luma compiled a shader
   do
      result = test.Run(scene, color, usage);
   while (luma_motion.Refusals(reason.c_str()) == before && GetTickCount64() - start < 3'000);
   Report(luma_motion.Refusals(reason.c_str()) > before, "refused: " + reason);
   if (color)
      Report(result.color[SIZE * SIZE / 2 + SIZE / 2] == 0.5f, "  the game draws it");
}

void TestRefusedPipelines(Test& test, uint32_t max_sets)
{
   test.SetObject(0, At(0, 0));
   const auto expect = [&](const char* reason, const PipelineOptions& pipeline_options, const std::function<void(VkCommandBuffer)>& set = nullptr, const PassOptions* in = nullptr) {
      const PassOptions& pass = in ? *in : test.plain;
      const VkPipeline pipeline = test.CreatePipeline(pipeline_options);
      ExpectRefusal(test, reason, test.InPass(pass, [&](VkCommandBuffer commands) {
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         if (!pipeline_options.layout && !pipeline_options.heaps)
            test.BindSlot(commands, 0);
         constexpr VkDeviceSize OFFSET = 0;
         vkCmdBindVertexBuffers(commands, 0, 1, &test.quad.buffer, &OFFSET);
         vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
         if (set)
            set(commands);
         if (pipeline_options.vertex_stage == VK_SHADER_STAGE_MESH_BIT_EXT)
            vkCmdDrawMeshTasksEXT(commands, 1, 1, 1);
         else if (pipeline_options.vertices)
            vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
         else
            vkCmdDraw(commands, 6, 1, 0, 0);
      }),
         pass.color.image);
   };
   expect("a geometry shader", {.stages = {{VK_SHADER_STAGE_GEOMETRY_BIT, "MotionGS"}}});
   expect("tessellation shaders",
      {.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST, .stages = {{VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, "MotionHS"}, {VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, "MotionDS"}}});
   SetOptions({.scene = test.plain.depth.image, .targets_only = true});
   expect("its pixel shader writes the depth", {.pixel = "MotionDepthPS"});
   SetOptions({.scene = test.plain.depth.image});
   expect("it writes to memory", {.vertex = "MotionWritingVS", .vertices = false});
   expect("its vertex shader is replaced", {.vertex = "MotionReplacedVS", .vertices = false});
   expect("several viewports", {.rects = 2}, [](VkCommandBuffer commands) {
      constexpr VkViewport VIEWPORTS[] = {{.width = SIZE, .height = SIZE, .maxDepth = 1.f}, {.width = SIZE, .height = SIZE, .maxDepth = 1.f}};
      constexpr VkRect2D SCISSORS[] = {AREA, AREA};
      vkCmdSetViewport(commands, 0, 2, VIEWPORTS);
      vkCmdSetScissor(commands, 0, 2, SCISSORS);
   });
   PassOptions views = test.plain;
   views.view_mask = 1;
   expect("it draws several views", {.view_mask = 1}, nullptr, &views);
   if (CanTest(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, "refused: its vertex input is dynamic"))
   {
      expect("its vertex input is dynamic", {.dynamic = {VK_DYNAMIC_STATE_VERTEX_INPUT_EXT}}, [](VkCommandBuffer commands) {
         constexpr VkVertexInputBindingDescription2EXT BINDING = {
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, .stride = sizeof(Vertex), .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1};
         constexpr VkVertexInputAttributeDescription2EXT ATTRIBUTE = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, .format = VK_FORMAT_R32G32B32_SFLOAT};
         vkCmdSetVertexInputEXT(commands, 1, &BINDING, 1, &ATTRIBUTE);
      });
   }
   const VkPipelineLayout empty = CreatePipelineLayout({});
   if (CanTest(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, "refused: descriptor buffers"))
      expect("descriptor buffers", {.vertex = "MotionPlainVS", .layout = empty, .vertices = false, .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT});
   if (CanTest(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, "refused: descriptor heaps"))
      expect("descriptor heaps", {.vertex = "MotionPlainVS", .vertices = false, .heaps = true});
   if (CanTest(VK_EXT_MESH_SHADER_EXTENSION_NAME, "refused: a mesh shader"))
      expect("a mesh shader", {.vertex = "MotionMS", .vertex_stage = VK_SHADER_STAGE_MESH_BIT_EXT, .vertices = false});
   const std::vector<VkDescriptorSetLayout> sets(max_sets, CreateSetLayout({}));
   expect("descriptor sets and the device has no more", {.vertex = "MotionPlainVS", .layout = CreatePipelineLayout(sets), .vertices = false});

   // Not worth a reason
   const auto count = [&](const char* what, uint32_t reason, const PipelineOptions& pipeline_options) {
      const VkPipeline pipeline = test.CreatePipeline(pipeline_options);
      MotionStats stats;
      const Result result = test.Move([&](bool) { return test.InPass(test.plain, [&](VkCommandBuffer commands) { test.DrawQuad(commands, pipeline); }); }, test.plain.color.image, &stats);
      Report(stats.rejected[reason] == 1 && stats.draws == 0, std::string("no vectors for ") + what);
   };
   count("a draw without a depth test", DepthTest, {.depth_test = false});
   count("lines", Shaders, {.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST});
}

void TestGeneratedDraw(Test& test)
{
   constexpr VkDrawIndirectCommand COMMAND = {6, 1, 0, 0};
   constexpr VkIndirectCommandsLayoutTokenEXT TOKEN = {.sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT, .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_EXT};
   const VkIndirectCommandsLayoutCreateInfoEXT layout_info = {.sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_CREATE_INFO_EXT,
      .shaderStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
      .indirectStride = sizeof(COMMAND),
      .pipelineLayout = test.layout,
      .tokenCount = 1,
      .pTokens = &TOKEN};
   const VkIndirectCommandsLayoutEXT layout = CREATE(IndirectCommandsLayoutEXT, layout_info);
   VkGeneratedCommandsPipelineInfoEXT pipeline = {.sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT, .pipeline = test.uniform};
   const VkGeneratedCommandsMemoryRequirementsInfoEXT requirements_info = {
      .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_MEMORY_REQUIREMENTS_INFO_EXT, .pNext = &pipeline, .indirectCommandsLayout = layout, .maxSequenceCount = 1, .maxDrawCount = 1};
   VkMemoryRequirements2 requirements = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
   vkGetGeneratedCommandsMemoryRequirementsEXT(device, &requirements_info, &requirements);
   const Buffer arguments = CreateBuffer(sizeof(COMMAND), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
   memcpy(arguments.data, &COMMAND, sizeof(COMMAND));
   const auto get_address = [](VkBuffer buffer) {
      const VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
      return vkGetBufferDeviceAddress(device, &info);
   };
   VkDeviceAddress preprocess = 0;
   if (const VkDeviceSize size = requirements.memoryRequirements.size)
   {
      // Its usage has no bit in the first flags
      constexpr VkBufferUsageFlags2CreateInfoKHR USAGE = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR, .usage = VK_BUFFER_USAGE_2_PREPROCESS_BUFFER_BIT_EXT | VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT_KHR};
      const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &USAGE, .size = size};
      const VkBuffer buffer = CREATE(Buffer, info);
      VkMemoryRequirements buffer_requirements = {};
      vkGetBufferMemoryRequirements(device, buffer, &buffer_requirements);
      constexpr VkMemoryAllocateFlagsInfo WITH_ADDRESS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
      const VkDeviceMemory memory = Allocate(buffer_requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &WITH_ADDRESS);
      cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
      Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
      preprocess = get_address(buffer);
   }
   const VkGeneratedCommandsInfoEXT info = {.sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT,
      .pNext = &pipeline,
      .shaderStages = layout_info.shaderStages,
      .indirectCommandsLayout = layout,
      .indirectAddress = get_address(arguments.buffer),
      .indirectAddressSize = sizeof(COMMAND),
      .preprocessAddress = preprocess,
      .preprocessSize = requirements.memoryRequirements.size,
      .maxSequenceCount = 1,
      .maxDrawCount = 1};
   for (uint32_t i = 0; i < 6; i++)
      memcpy(test.cpu_vertices.data + i * sizeof(Vertex), &QUAD[INDICES[i]], sizeof(Vertex));
   ExpectRefusal(test, "generated commands", test.InPass(test.plain, [&](VkCommandBuffer commands) {
      test.Bind(commands, test.uniform, test.cpu_vertices.buffer);
      vkCmdExecuteGeneratedCommandsEXT(commands, VK_FALSE, &info);
   }),
      test.plain.color.image);
}

// As soft particles: the depth of their pass is among their descriptors, in another layout by the time they are drawn again
void TestSoftDraws(Test& test)
{
   const PassOptions pass = {.color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
      .depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)};
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT}, {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT}};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(BINDINGS);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   const VkDescriptorSet set = AllocateSet(CreateSetPool(1, SIZES), set_layout);
   const VkDescriptorBufferInfo buffer = {test.uniforms.buffer, 0, sizeof(Object)};
   const VkDescriptorImageInfo image = {.imageView = pass.depth.view, .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
   const VkWriteDescriptorSet writes[] = {
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &buffer},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &image}};
   vkUpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);
   SetOptions({.scene = pass.depth.image, .masks = true});
   const std::pair<VkBlendFactor, const char*> cases[] = {{VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, "it reads a target of its own pass"}, {VK_BLEND_FACTOR_ONE, "its draw reads a target of its own pass"}};
   for (const auto& [blend, reason] : cases)
   {
      const VkPipeline pipeline = test.CreatePipeline({.pixel = "MotionGlassPS", .layout = layout, .depth_write = false, .blend = blend});
      ExpectRefusal(test, reason, test.InPass(pass, [&](VkCommandBuffer commands) {
         constexpr uint32_t OFFSET = 0;
         test.Bind(commands, pipeline, test.quad.buffer);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 1, &OFFSET);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      }),
         VK_NULL_HANDLE);
   }
   SetOptions({.scene = test.plain.depth.image});
}

void TestRefusedDraws(Test& test)
{
   test.SetObject(0, At(0, 0));
   TestSoftDraws(test);
   if (CanTest(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, "refused: generated commands"))
      TestGeneratedDraw(test);
   if (CanTest(VK_EXT_MULTI_DRAW_EXTENSION_NAME, "refused: the number of the draw in a multi draw"))
   {
      const VkPipeline numbered = test.CreatePipeline({.vertex = "MotionNumberedVS"});
      ExpectRefusal(test, "the number of the draw in a multi draw", test.InPass(test.plain, [&](VkCommandBuffer commands) {
         constexpr VkMultiDrawInfoEXT DRAWS[] = {{0, 3}, {3, 3}};
         test.Bind(commands, numbered, test.cpu_vertices.buffer);
         vkCmdDrawMultiEXT(commands, 2, DRAWS, 1, 0, sizeof(DRAWS[0]));
      }),
         test.plain.color.image);
   }

   if (!CanTest(VK_EXT_SHADER_OBJECT_EXTENSION_NAME, "refused: shader objects"))
      return;
   const std::vector<char> code = ReadShader("MotionPlainVS");
   const VkShaderCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
      .stage = VK_SHADER_STAGE_VERTEX_BIT,
      .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
      .codeSize = code.size(),
      .pCode = code.data(),
      .pName = "MotionPlainVS"};
   VkShaderEXT shader = VK_NULL_HANDLE;
   Check(vkCreateShadersEXT(device, 1, &info, nullptr, &shader), "vkCreateShadersEXT");
   ExpectRefusal(test, "shader objects", test.InPass(test.plain, [&](VkCommandBuffer commands) {
      constexpr VkShaderStageFlagBits STAGES[] = {
         VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_MESH_BIT_EXT};
      const VkShaderEXT shaders[std::size(STAGES)] = {shader};
      // All stages of the device's features have to be bound
      const bool has_meshes = std::ranges::contains(extensions_of_cases, VK_EXT_MESH_SHADER_EXTENSION_NAME);
      vkCmdBindShadersEXT(commands, uint32_t(std::size(STAGES)) - (has_meshes ? 0 : 1), STAGES, shaders);
      constexpr VkViewport VIEWPORT = {.width = SIZE, .height = SIZE, .maxDepth = 1.f};
      vkCmdSetViewportWithCount(commands, 1, &VIEWPORT);
      vkCmdSetScissorWithCount(commands, 1, &AREA);
      vkCmdSetVertexInputEXT(commands, 0, nullptr, 0, nullptr);
      vkCmdSetPrimitiveTopology(commands, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
      vkCmdSetPrimitiveRestartEnable(commands, VK_FALSE);
      vkCmdSetRasterizerDiscardEnable(commands, VK_TRUE); // Without the states of the rest
      vkCmdDraw(commands, 6, 1, 0, 0);
   }),
      VK_NULL_HANDLE);
   vkDestroyShaderEXT(device, shader, nullptr);
}

void TestRefusedPasses(Test& test)
{
   test.SetObject(0, At(0, 0));
   const Recorder scene = test.InPass(test.plain, [&](VkCommandBuffer commands) { test.DrawQuad(commands, test.uniform); });
   ExpectRefusal(test, "submitted several times at once", scene, test.plain.color.image, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);

   constexpr VkQueryPoolCreateInfo POOL = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
   const VkQueryPool queries = CREATE(QueryPool, POOL);
   ExpectRefusal(test, "count in the game's query", [&](VkCommandBuffer commands) {
      vkCmdResetQueryPool(commands, queries, 0, 1);
      vkCmdBeginQuery(commands, queries, 0, 0);
      scene(commands);
      vkCmdEndQuery(commands, queries, 0); }, test.plain.color.image);

   const auto expect_depth = [&](const char* reason, const PassOptions& pass, VkSampleCountFlagBits samples, bool reads) {
      SetOptions({.scene = pass.depth.image});
      const VkPipeline pipeline = test.CreatePipeline({.samples = samples});
      ExpectRefusal(test, reason, test.InPass(pass, [&](VkCommandBuffer commands) { test.DrawQuad(commands, pipeline); }), reads ? pass.color.image : VK_NULL_HANDLE);
   };
   constexpr VkImageUsageFlags DEPTH_USAGE = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   PassOptions pass = test.plain;
   pass.color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, SIZE, VK_SAMPLE_COUNT_4_BIT);
   pass.depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_USAGE, SIZE, VK_SAMPLE_COUNT_4_BIT);
   expect_depth("its depth is multisampled", pass, VK_SAMPLE_COUNT_4_BIT, false);
   pass = test.plain;
   pass.depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_USAGE | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
   pass.depth_store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   expect_depth("its depth is gone after it", pass, VK_SAMPLE_COUNT_1_BIT, true);
   pass.depth = CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_USAGE, SIZE, VK_SAMPLE_COUNT_1_BIT, 2);
   expect_depth("it draws to several layers", pass, VK_SAMPLE_COUNT_1_BIT, true);

   SetOptions({.scene = test.baked.depth.image});
   PassOptions two = test.baked;
   two.pass = CreateScenePass(true);
   const VkImageView views[] = {two.color.view, two.depth.view};
   two.framebuffer = CreateFramebuffer(two.pass, SIZE, SIZE, views);
   const VkPipeline first = test.CreatePipeline({.pass = two.pass}), baked = test.CreatePipeline({.pass = test.baked.pass});
   ExpectRefusal(test, "several subpasses", test.InPass(two, [&](VkCommandBuffer commands) {
      test.DrawQuad(commands, first);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
   }),
      two.color.image);
   PassOptions indirectly = test.baked;
   indirectly.contents = VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
   const VkCommandBuffer secondary = AllocateCommands(test.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   ExpectRefusal(test, "secondary command buffers", test.InPass(indirectly, [&](VkCommandBuffer commands) {
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = test.baked.pass};
      Begin(secondary, &inheritance);
      Test::SetRects(secondary);
      test.DrawQuad(secondary, baked);
      End(secondary);
      vkCmdExecuteCommands(commands, 1, &secondary);
   }),
      indirectly.color.image);
   SetOptions({.scene = test.plain.depth.image});

   PassOptions rendering = test.plain;
   rendering.contents = VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
   const auto record = [&](const void* chain, VkRenderPass render_pass, VkPipeline pipeline) {
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = chain, .renderPass = render_pass};
      Begin(secondary, &inheritance);
      Test::SetRects(secondary);
      test.DrawQuad(secondary, pipeline);
      End(secondary);
   };
   ExpectRefusal(test, "secondary command buffers", test.InPass(rendering, [&](VkCommandBuffer commands) {
      constexpr VkCommandBufferInheritanceRenderingInfo INHERITED = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
         .colorAttachmentCount = 1,
         .pColorAttachmentFormats = &COLOR,
         .depthAttachmentFormat = DEPTH,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      record(&INHERITED, VK_NULL_HANDLE, test.uniform);
      vkCmdExecuteCommands(commands, 1, &secondary);
   }),
      rendering.color.image);
   const Result after = test.Move([&](bool moved) -> Recorder { return [&, moved](VkCommandBuffer commands) {
      record(nullptr, test.baked.pass, baked);
      test.InPass(indirectly, [&](VkCommandBuffer) { vkCmdExecuteCommands(commands, 1, &secondary); })(commands);
      test.InPass(test.plain, [&](VkCommandBuffer) {
         test.SetObject(1, moved ? At(2, -4) : At(0, 0));
         test.Bind(commands, test.uniform, test.quad.buffer);
         test.BindSlot(commands, 1);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      })(commands); }; },
      test.plain.color.image);
   constexpr Quad AFTER[] = {{2, -4, {-2.f, 4.f}}};
   Test::ExpectVectors("a scene after a pass on a secondary command buffer", after, AFTER);
   test.SetObject(0, At(0, 0));

   // The first pass of the frame has the scene's size
   const PassOptions small = CreateSmallPass();
   const Recorder both = [&](VkCommandBuffer commands) {
      scene(commands);
      SetOptions({.scene = small.depth.image});
      test.BeginPass(commands, small);
      const VkRect2D area = {{0, 0}, {SIZE / 2, SIZE / 2}};
      vkCmdSetScissor(commands, 0, 1, &area);
      test.DrawQuad(commands, test.uniform);
      vkCmdEndRendering(commands);
      SetOptions({.scene = test.plain.depth.image});
   };
   MotionStats stats;
   test.Move([&](bool) { return both; }, VK_NULL_HANDLE, &stats);
   Report(stats.rejected[Size] == 1 && stats.draws == 1, "no vectors for a pass of another size");

   // The last one: the next command buffers of its kind get none
   luma_motion.EndFrame(true);
   constexpr VkCommandBufferBeginInfo STATIC = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   Check(vkBeginCommandBuffer(test.frame_commands, &STATIC), "vkBeginCommandBuffer");
   scene(test.frame_commands);
   End(test.frame_commands);
   test.Submit(test.frame_commands);
   test.Submit(test.frame_commands);
   MotionScene ended;
   luma_motion.EndScene(&ended);
   ExpectRefusal(test, "recorded once and submitted again and again", scene, test.plain.color.image, 0);
}

// ---- What it costs ----

// Of draws with a uniform of their own each, as the game records them and as the GPU runs them
void MeasureCost(Test& test)
{
   constexpr uint32_t DRAWS = 2000, FRAMES = 60;
   constexpr VkQueryPoolCreateInfo POOL = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   const VkQueryPool queries = CREATE(QueryPool, POOL);
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   for (uint32_t i = 0; i < DRAWS; i++)
      test.SetObject(i, At(int(i % 48) - 24, int(i / 48) - 21));
   double base[2] = {};
   for (const bool active : {false, true})
   {
      std::vector<double> recording, running;
      for (uint32_t frame = 0; frame < FRAMES; frame++)
      {
         luma_motion.EndFrame(active);
         Begin(test.frame_commands);
         vkCmdResetQueryPool(test.frame_commands, queries, 0, 2);
         vkCmdWriteTimestamp(test.frame_commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, queries, 0);
         const auto start = std::chrono::steady_clock::now();
         test.BeginPass(test.frame_commands, test.plain);
         test.Bind(test.frame_commands, test.uniform, test.quad.buffer);
         for (uint32_t i = 0; i < DRAWS; i++)
         {
            test.BindSlot(test.frame_commands, i);
            vkCmdDrawIndexed(test.frame_commands, 6, 1, 0, 0, 0);
         }
         vkCmdEndRendering(test.frame_commands);
         recording.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
         MotionScene scene;
         luma_motion.EndScene(&scene);
         vkCmdWriteTimestamp(test.frame_commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, queries, 1);
         End(test.frame_commands);
         test.Submit(test.frame_commands);
         uint64_t times[2] = {};
         Check(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(times), times, sizeof(times[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
         running.push_back(double(times[1] - times[0]) * properties.limits.timestampPeriod / 1000.);
      }
      const auto median = [](std::vector<double>& values) {
         std::ranges::nth_element(values, values.begin() + values.size() / 2);
         return values[values.size() / 2];
      };
      const double times[2] = {median(recording), median(running)};
      if (!active)
         std::ranges::copy(times, base);
      printf("  %s: %.3f us of the CPU's per draw, %.1f us of the GPU's for %u draws\n", active ? "with motion vectors" : "without", times[0] / DRAWS, times[1], DRAWS);
   }
   Report(Test::GetStats().matched == DRAWS, "every draw has its last one", std::to_string(Test::GetStats().matched));
}

Test CreateTest()
{
   Test test;
   test.family = FindGraphicsFamily();
   test.queue = GetQueue(test.family);
   test.pool = CreateCommandPool(test.family);
   test.frame_commands = AllocateCommands(test.pool);
   test.fence = CreateFence();
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
   test.set_layout = CreateSetLayout(BINDINGS);
   test.layout = CreatePipelineLayout({&test.set_layout, 1}, {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Object)});
   test.set = AllocateSet(CreateSetPool(1, SIZES), test.set_layout);
   test.readback = CreateBuffer(SIZE * SIZE * 10, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
   test.uniforms = CreateBuffer(Test::SLOT * Test::SLOTS, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   test.storage = CreateBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   test.indices = CreateBuffer(sizeof(INDICES), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   test.cpu_vertices = CreateBuffer(4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   memcpy(test.indices.data, INDICES, sizeof(INDICES));
   memset(test.storage.data, 0, 4096);
   const VkDescriptorBufferInfo buffers[] = {{test.uniforms.buffer, 0, sizeof(Object)}, {test.storage.buffer, 0, VK_WHOLE_SIZE}};
   const VkWriteDescriptorSet writes[] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = test.set,
                                             .dstBinding = 0,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                             .pBufferInfo = &buffers[0]},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = test.set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[1]}};
   vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

   test.quad.buffer = CreateGpuVertices(sizeof(QUAD));
   Begin(test.frame_commands);
   // vkCmdUpdateBuffer isn't one of VulkanApp.hpp's
   reinterpret_cast<PFN_vkCmdUpdateBuffer>(GetDeviceFunction("vkCmdUpdateBuffer"))(test.frame_commands, test.quad.buffer, 0, sizeof(QUAD), QUAD);
   WaitForCopies(test.frame_commands);
   End(test.frame_commands);
   test.Submit(test.frame_commands);

   constexpr VkImageUsageFlags COLOR_USAGE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, DEPTH_USAGE = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   for (PassOptions* pass : {&test.plain, &test.other, &test.baked})
   {
      pass->color = CreateTarget(COLOR, VK_IMAGE_ASPECT_COLOR_BIT, COLOR_USAGE);
      pass->depth = pass == &test.baked ? CreateTarget(DEPTH_STENCIL, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, DEPTH_USAGE) : CreateTarget(DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_USAGE);
   }
   test.baked.pass = CreateScenePass();
   const VkImageView views[] = {test.baked.color.view, test.baked.depth.view};
   test.baked.framebuffer = CreateFramebuffer(test.baked.pass, SIZE, SIZE, views);
   return test;
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll> [cost]", argc);
   const bool cost = argc > 3 && strcmp(argv[3], "cost") == 0;
   SetEnvironmentVariableA("LUMA_TEST_MOTION", "1");
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
#define LOAD_LUMA(name, result, ...)                                                                       \
   luma_motion.name = reinterpret_cast<result (*)(__VA_ARGS__)>(GetProcAddress(luma, "LumaMotion" #name)); \
   if (!luma_motion.name)                                                                                  \
      Fail("LumaMotion" #name, 0);
   LUMA_MOTION_FUNCTIONS(LOAD_LUMA)
   const auto is_ready = reinterpret_cast<bool (*)(VkDevice, const char*)>(GetProcAddress(luma, "LumaVariantsReady"));
   if (!is_ready)
      Fail("LumaVariantsReady", 0);
   Report(luma_motion.RefusesConfigs(), "a config without its scene and a second one are refused");

   if (cost)
      CreateInstance("Luma motion vector test", VK_API_VERSION_1_3, nullptr, {"VK_LAYER_LUMA_present"});
   else
      CreateInstance("Luma motion vector test", VK_API_VERSION_1_3, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   FindGpu(argv[1]);
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   const uint32_t family = FindGraphicsFamily();
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   const auto get_features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFeatures2"));
   if (!get_features)
      Fail("vkGetPhysicalDeviceFeatures2", 0);
   void* chain = nullptr;
   const auto enable = [&]<typename Features>(const char* extension, Features& features, VkBool32 Features::* feature) {
      Features supported = {.sType = features.sType};
      VkPhysicalDeviceFeatures2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported};
      if (HasExtension(extension))
         get_features(physical_device, &query);
      printf("  %s: %s\n", extension, supported.*feature ? "yes" : "no");
      if (!(supported.*feature))
         return;
      extensions_of_cases.push_back(extension);
      extensions.push_back(extension);
      features.*feature = VK_TRUE;
      features.pNext = chain;
      chain = &features;
   };
   VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffers = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
   VkPhysicalDeviceShaderObjectFeaturesEXT shader_objects = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT};
   VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vertex_input = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
   VkPhysicalDeviceMultiDrawFeaturesEXT multi_draw = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT};
   VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT libraries = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
   enable(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, descriptor_buffers, &VkPhysicalDeviceDescriptorBufferFeaturesEXT::descriptorBuffer);
   enable(VK_EXT_SHADER_OBJECT_EXTENSION_NAME, shader_objects, &VkPhysicalDeviceShaderObjectFeaturesEXT::shaderObject);
   enable(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, vertex_input, &VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT::vertexInputDynamicState);
   enable(VK_EXT_MULTI_DRAW_EXTENSION_NAME, multi_draw, &VkPhysicalDeviceMultiDrawFeaturesEXT::multiDraw);
   enable(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, libraries, &VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT::graphicsPipelineLibrary);
   VkPhysicalDeviceMeshShaderFeaturesEXT meshes = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
   VkPhysicalDeviceDescriptorHeapFeaturesEXT heaps = {.sType = HEAP_FEATURES};
   VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT generated = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT};
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .maintenance5 = VK_TRUE};
   enable(VK_EXT_MESH_SHADER_EXTENSION_NAME, meshes, &VkPhysicalDeviceMeshShaderFeaturesEXT::meshShader);
   enable(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, heaps, &VkPhysicalDeviceDescriptorHeapFeaturesEXT::descriptorHeap);
   enable(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, generated, &VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT::deviceGeneratedCommands);
   if (heaps.descriptorHeap)
      extensions.push_back("VK_KHR_shader_untyped_pointers");
   if (heaps.descriptorHeap || generated.deviceGeneratedCommands)
   {
      extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
      maintenance5.pNext = chain;
      chain = &maintenance5;
   }
   if (libraries.graphicsPipelineLibrary)
      extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
   VkPhysicalDeviceVulkan11Features features11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = chain, .multiview = VK_TRUE, .shaderDrawParameters = VK_TRUE};
   VkPhysicalDeviceVulkan12Features features12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &features11, .drawIndirectCount = VK_TRUE, .bufferDeviceAddress = VK_TRUE};
   features12.separateDepthStencilLayouts = VK_TRUE;
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .dynamicRendering = VK_TRUE};
   constexpr VkPhysicalDeviceFeatures FEATURES = {.geometryShader = VK_TRUE, .tessellationShader = VK_TRUE, .multiViewport = VK_TRUE, .vertexPipelineStoresAndAtomics = VK_TRUE, .shaderInt64 = VK_TRUE};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data(),
      .pEnabledFeatures = &FEATURES});
   VK_MOTION_FUNCTIONS(LOAD_DEVICE)
   if (multi_draw.multiDraw)
   {
      LOAD_DEVICE(vkCmdDrawMultiEXT)
      LOAD_DEVICE(vkCmdDrawMultiIndexedEXT)
   }
   if (meshes.meshShader)
      LOAD_DEVICE(vkCmdDrawMeshTasksEXT)
   if (generated.deviceGeneratedCommands)
   {
      VK_GENERATED_FUNCTIONS(LOAD_DEVICE)
   }
   if (vertex_input.vertexInputDynamicState || shader_objects.shaderObject)
      LOAD_DEVICE(vkCmdSetVertexInputEXT)
   if (shader_objects.shaderObject)
   {
      VK_SHADER_OBJECT_FUNCTIONS(LOAD_DEVICE)
   }

   Test test = CreateTest();
   test.uniform = test.CreatePipeline({});
   SetOptions({.scene = test.plain.depth.image});
   if (cost)
   {
      // Once for the pipeline
      test.Move([&](bool) { return test.InPass(test.plain, [&](VkCommandBuffer commands) { test.DrawQuad(commands, test.uniform); }); }, VK_NULL_HANDLE);
      MeasureCost(test);
      DestroyDevice();
      EndApp();
   }
   // In a 32 bit app Luma's shaders compile while it presents, and one of the cases needs its replacement
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan motion vector test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   swapchain.Create(160, 90);
   const VkSemaphore acquired = CreateSemaphoreObject();
   for (const uint64_t start = GetTickCount64(); !is_ready(device, "MotionReplacedVS") || !is_ready(device, "MotionReplacedPS") || !is_ready(device, "MotionLumaPS");)
   {
      if (GetTickCount64() - start > 60'000)
         Fail("Luma's shaders aren't compiled", 0);
      PumpMessages();
      const uint32_t image = swapchain.Acquire(acquired);
      Begin(test.frame_commands);
      ClearForPresent(test.frame_commands, swapchain.images[image]);
      End(test.frame_commands);
      Submit(test.queue, test.frame_commands, acquired, swapchain.rendered[image], test.fence);
      Present(test.queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(test.fence);
   }
   TestConstants(test);
   TestBuffers(test);
   TestAddresses(test);
   TestVertices(test);
   TestIndirect(test);
   TestMultiDraw(test);
   TestLarge(test);
   TestObjects(test);
   TestCameras(test);
   TestJitter(test);
   TestBlended(test);
   TestMasks(test);
   TestFrames(test);
   TestScaled(test);
   TestRefusedPipelines(test, properties.limits.maxBoundDescriptorSets);
   TestRefusedDraws(test);
   TestRefusedPasses(test);

   // The dev MCP looks at the last frames
   SetOptions({.scene = test.plain.depth.image, .can_fill = true, .masks = true, .excludes_blended = true});
   const VkPipeline glass = test.CreatePipeline({.pixel = "MotionGlassPS", .depth_write = false, .blend = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA});
   WatchStdin();
   bool is_told = false;
   const uint64_t shown = GetTickCount64();
   for (int frame = 0; !quit; frame++)
   {
      // Its masks' pipeline takes longer than some frames
      if (!is_told && frame >= 8 && (Test::GetStats().reactive != 0 || GetTickCount64() - shown > 5'000))
      {
         is_told = true;
         printf("ready\n");
         fflush(stdout);
      }
      PumpMessages();
      const uint32_t image = swapchain.Acquire(acquired);
      luma_motion.EndFrame(true);
      Begin(test.frame_commands);
      test.BeginPass(test.frame_commands, test.plain);
      test.SetObject(0, At(frame % 2 * 2, 0));
      test.DrawQuad(test.frame_commands, test.uniform);
      test.SetObject(1, At(20, 0));
      test.Bind(test.frame_commands, glass, test.quad.buffer);
      test.BindSlot(test.frame_commands, 1);
      vkCmdDrawIndexed(test.frame_commands, 6, 1, 0, 0, 0);
      vkCmdEndRendering(test.frame_commands);
      MotionScene scene;
      luma_motion.EndScene(&scene);
      ClearForPresent(test.frame_commands, swapchain.images[image]);
      End(test.frame_commands);
      Submit(test.queue, test.frame_commands, acquired, swapchain.rendered[image], test.fence);
      Present(test.queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(test.fence);
   }
   DestroyDevice(swapchain.handle);
   EndApp();
}
